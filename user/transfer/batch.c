/*
 * batch.c - a list of copies, moves or deletes, done through transferk
 * (TR4). The contract is batch.h; the protocol is protocol.h.
 *
 * HOW. The items are sorted (a heap sort over a small array of entries
 * pointing into them: O(n log n), nothing copied) by source folder,
 * destination, op, rule and flags; each run of equal keys is one group,
 * cut into transferk jobs of TJ_SOURCES_MAX sources. Each job is asked
 * for with tc_job_new_named, followed (its progress events to
 * on_progress; its record read every second in case an event was lost
 * to a full port) until it ends, waits for the person or pauses, and
 * then its top items are read (TX_FILTER_TOPS, paged) into the items:
 * `top` is the index among the job's sources, `name` where it went.
 * A record from transferk is trusted no further than its bounds: a top
 * index past the job's sources is ignored, a name is cut to its buffer.
 */
#include "kovalen.h"
#include "fileops/fileops.h"
#include "transfer/batch.h"

#define FOLLOW_STEP_MS  100             /* a look at the port, and at cancel */
#define RECORD_EVERY_MS 1000            /* the job's record, in case an     */
                                        /* event was lost (a full port)     */
#define NAME_EVERY_MS   250             /* the current file's name, looked  */
                                        /* up at most this often (on_current) */

static bool asked_to_stop(const struct tb_batch *b)
{
    return b->cancelled != NULL && b->cancelled(b->arg);
}

static void note(struct tb_batch *b, const char *what, const char *why)
{
    b->failures++;
    if (b->note != NULL)
        b->note(b->arg, what, why);
}

/* ------------------------------------------------------ following a job -- */

struct follow {
    struct tb_batch *b;
    uint64_t id;                        /* 0 until transferk answered      */
    uint64_t before_bytes;
    uint32_t before_items;
    uint32_t current;                   /* transferk's item worked on now   */
    uint32_t named;                     /* ... the one on_current was told  */
    uint64_t next_name;                 /* uptime: the next lookup allowed  */
};

static void on_progress(void *arg, const struct tx_progress *p)
{
    struct follow *f = arg;
    if (f->id == 0 || p->job != f->id)
        return;
    f->current = p->current;
    if (f->b->on_progress != NULL)
        f->b->on_progress(f->b->arg, p, f->before_bytes, f->before_items);
}

/*
 * The name of the item transferk works on now, for on_current. The item
 * index alone (tx_progress.current) has no name; TX_FILES does: asked
 * with TX_FILTER_ITEM for that item it gives its one record, whatever
 * comes before it in the list (K931: TX_FILTER_LEFT's first page, read
 * until then, didn't hold it when more than 256 folders still open or
 * files the person sent to the end came before it). A transferk from
 * before K931 refuses the filter as unknown: then the first page of the
 * items left is searched, as before. Nothing found, or the lookup
 * refused: "" - the caller says something truer than a guess. The
 * record's name is cut to its buffer (transferk is trusted no further
 * than its bounds).
 */
void tb_current_name(struct tc_client *c, uint64_t job, uint32_t want, char *name,
                     size_t size)
{
    if (size == 0)
        return;
    name[0] = '\0';
    if (want == TJ_NONE)
        return;
    struct tx_files_head head;
    struct tx_file_record *recs = NULL;
    uint32_t next = 0;
    struct tx_reply r;
    int err = tc_files(c, job, want, TX_FILTER_ITEM, &head, &recs, &next, &r);
    if (err == -EINVAL && r.rule == TX_RULE_BAD_MESSAGE)
        err = tc_files(c, job, 0, TX_FILTER_LEFT, &head, &recs, &next, &r);
    if (err < 0)
        return;
    for (uint32_t k = 0; k < head.count; k++)
        if (recs[k].item == want || (name[0] == '\0' && recs[k].current)) {
            snprintf(name, size, "%.*s", (int)sizeof recs[k].name - 1, recs[k].name);
            if (recs[k].item == want)
                break;
        }
    free(recs);
}

static void tell_current(struct tc_client *c, struct follow *f)
{
    uint32_t want = f->current;
    f->named = want;
    f->next_name = uptime_ms() + NAME_EVERY_MS;
    char name[TJ_NAME_MAX];
    tb_current_name(c, f->id, want, name, sizeof name);
    f->b->on_current(f->b->arg, want, name);
}

/* Has the job ended, or does it wait for the person (Transfers)? */
static bool settled(uint8_t state)
{
    return state == TX_WAITING || state == TX_FINISHED || state == TX_CANCELLED ||
           state == TX_FAILED || state == TX_PAUSED || state == TX_ASKING;
}

/* The job's whole record (TX_LIST). -ENOENT: it was forgotten. */
static int job_record(struct tc_client *c, uint64_t id, struct tx_job_record *out)
{
    struct tx_job_record *all = NULL;
    uint32_t count = 0;
    struct tx_reply r;
    int err = tc_list(c, &all, &count, &r);
    if (err < 0)
        return err;
    err = -ENOENT;
    for (uint32_t i = 0; i < count; i++)
        if (all[i].job == id) {
            *out = all[i];
            err = 0;
            break;
        }
    free(all);
    return err;
}

/* Follow job f->id until it settles (asked to stop: TX_CANCEL once). */
static int follow_job(struct tc_client *c, struct follow *f, struct tx_job_record *out)
{
    bool cancel_sent = false;
    uint64_t next_look = 0;
    for (;;) {
        if (!cancel_sent && asked_to_stop(f->b)) {
            struct tx_reply r;
            (void)tc_control(c, TX_CANCEL, f->id, &r);  /* (ended meanwhile: fine) */
            cancel_sent = true;
            next_look = 0;
        }
        int err = tc_wait(c, FOLLOW_STEP_MS);
        if (err == -EINTR)
            continue;                   /* a signal: look at `cancelled` */
        if (err < 0 && err != -ETIMEDOUT)
            return err;                 /* transferk has gone */
        uint64_t now = uptime_ms();
        if (f->b->on_current != NULL && f->current != f->named && now >= f->next_name)
            tell_current(c, f);
        if (now < next_look)
            continue;
        next_look = now + RECORD_EVERY_MS;
        err = job_record(c, f->id, out);
        if (err < 0)
            return err;
        if (settled(out->state))
            return 0;
    }
}

/* Is `err` transferk gone (stop the batch), rather than one refusal? */
static bool gone(int err)
{
    return err == -ECONNRESET || err == -EPIPE || err == -ETIMEDOUT || err == -EBADF ||
           err == -ENOENT;
}

/*
 * One transferk job over items at[0..n-1] (one group's). 0, or a
 * negative errno when the batch should stop (transferk gone, or asked to
 * stop and the job was cancelled).
 */
static int run_job(struct tc_client *c, struct tb_batch *b, struct tb_item **at, uint32_t n)
{
    const struct tb_item *first = at[0];
    const char **sources = calloc(n, sizeof *sources);
    const char **names = calloc(n, sizeof *names);
    if (sources == NULL || names == NULL) {
        free(sources);
        free(names);
        return -ENOMEM;
    }
    bool named = (first->flags & TJ_RESTORE) != 0;
    for (uint32_t k = 0; k < n; k++) {
        sources[k] = at[k]->source;
        names[k] = at[k]->name != NULL ? at[k]->name : "";
        named |= names[k][0] != '\0';
    }
    struct follow f = { .b = b, .before_bytes = b->bytes, .before_items = b->items_done,
                        .current = TJ_NONE, .named = TJ_NONE };
    c->on_progress = on_progress;
    c->progress_arg = &f;
    struct tx_reply r;
    memset(&r, 0, sizeof r);
    const char *dest = first->dest != NULL ? first->dest : "";
    int err = tc_job_new_named(c, first->op, first->conflict, first->flags, dest, sources,
                               named ? names : NULL, n, &f.id, &r);
    free(sources);
    free(names);
    if (err < 0) {
        c->on_progress = NULL;
        note(b, "Transfers refused it", r.text[0] != '\0' ? r.text : error_name(err));
        return r.rule == TX_RULE_NONE && gone(err) ? err : 0;
    }
    for (uint32_t k = 0; k < n; k++)
        at[k]->asked = true;
    b->last_job = f.id;
    b->jobs++;
    if (b->on_job != NULL)
        b->on_job(b->arg, f.id, at, n);
    if (b->queue_only) {
        c->on_progress = NULL;
        return 0;
    }
    struct tx_job_record rec;
    err = follow_job(c, &f, &rec);
    c->on_progress = NULL;
    if (err == -ENOENT) {
        /* transferk answers, but the job is no longer listed: it ended
         * and was dropped (transferk keeps the last 32 ended jobs)
         * before we looked. Its results can't be read; the rest goes on. */
        note(b, "A job ended, but its record was gone before it could be read",
             "many other jobs ended meanwhile; the Transfers window has the history");
        return 0;
    }
    if (err < 0) {
        note(b, "Transfers stopped answering", error_name(err));
        return err;
    }
    b->bytes += rec.bytes_done;
    b->items_done += rec.items_done;
    b->waiting += rec.items_aside;
    if (rec.state == TX_CANCELLED)
        b->was_cancelled = true;
    if (rec.state == TX_FAILED)
        note(b, "The job failed", rec.text[0] != '\0' ? rec.text : "(no reason given)");
    if ((rec.state == TX_PAUSED || rec.state == TX_ASKING) && !b->paused) {
        b->paused = true;
        snprintf(b->paused_why, sizeof b->paused_why, "%s",
                 rec.text[0] != '\0' ? rec.text : "paused");
    }

    /* Its top items: where each source went. */
    uint32_t from = 0;
    do {
        struct tx_files_head head;
        struct tx_file_record *recs = NULL;
        uint32_t next = 0;
        err = tc_files(c, f.id, from, TX_FILTER_TOPS, &head, &recs, &next, &r);
        if (err < 0) {
            note(b, "Can't read what the job did", r.text[0] != '\0' ? r.text : error_name(err));
            break;
        }
        for (uint32_t k = 0; k < head.count; k++) {
            const struct tx_file_record *t = &recs[k];
            if (t->top >= n)
                continue;               /* (not ours: never from transferk) */
            struct tb_item *it = at[t->top];
            it->done = t->state == TJ_DONE && !(t->done & TJ_DONE_SKIPPED);
            if (!it->done)
                continue;
            b->tops_done++;
            snprintf(it->landed, sizeof it->landed, "%.*s", (int)sizeof t->name - 1, t->name);
            /* Not the name asked for: a taken one, kept both. */
            const char *asked = it->name != NULL && it->name[0] != '\0' ? it->name
                                                                       : path_name(it->source);
            if (first->op != TJ_DELETE && !(first->flags & TJ_TRASH) &&
                strcmp(it->landed, asked) != 0)
                b->renamed++;
        }
        free(recs);
        from = next;
    } while (from != 0);
    if (b->was_cancelled && asked_to_stop(b))
        return -ECANCELED;
    return 0;
}

/* ------------------------------------------------- splitting the work -- */

/* One item, by its source folder (a prefix of its path) and its group. */
struct entry {
    struct tb_item *item;
    const char     *folder;
    uint32_t        folder_length;
    uint32_t        index;              /* its place in the list            */
};

static int entry_order(const struct entry *x, const struct entry *y)
{
    uint32_t n = x->folder_length < y->folder_length ? x->folder_length : y->folder_length;
    int c = memcmp(x->folder, y->folder, n);
    if (c == 0 && x->folder_length != y->folder_length)
        c = x->folder_length < y->folder_length ? -1 : 1;
    if (c == 0) {
        const char *dx = x->item->dest != NULL ? x->item->dest : "";
        const char *dy = y->item->dest != NULL ? y->item->dest : "";
        c = strcmp(dx, dy);
    }
    if (c == 0)
        c = (int)x->item->op - (int)y->item->op;
    if (c == 0)
        c = (int)x->item->conflict - (int)y->item->conflict;
    if (c == 0)
        c = x->item->flags < y->item->flags ? -1 : x->item->flags > y->item->flags;
    if (c == 0)
        c = x->index < y->index ? -1 : x->index > y->index;    /* the list's order */
    return c;
}

static bool same_group(const struct entry *x, const struct entry *y)
{
    const char *dx = x->item->dest != NULL ? x->item->dest : "";
    const char *dy = y->item->dest != NULL ? y->item->dest : "";
    return x->folder_length == y->folder_length &&
           memcmp(x->folder, y->folder, x->folder_length) == 0 && strcmp(dx, dy) == 0 &&
           x->item->op == y->item->op && x->item->conflict == y->item->conflict &&
           x->item->flags == y->item->flags;
}

/* Heap sort by entry_order: no extra memory, O(n log n) whatever the
 * order of the list (as fileops' listing.c sorts a folder). */
static void sift(struct entry *e, size_t at, size_t n)
{
    for (;;) {
        size_t big = at, l = 2 * at + 1, r = l + 1;
        if (l < n && entry_order(&e[l], &e[big]) > 0)
            big = l;
        if (r < n && entry_order(&e[r], &e[big]) > 0)
            big = r;
        if (big == at)
            return;
        struct entry t = e[at];
        e[at] = e[big];
        e[big] = t;
        at = big;
    }
}

static void sort_entries(struct entry *e, size_t n)
{
    if (n < 2)
        return;
    for (size_t i = n / 2; i-- > 0;)
        sift(e, i, n);
    for (size_t end = n - 1; end > 0; end--) {
        struct entry t = e[0];
        e[0] = e[end];
        e[end] = t;
        sift(e, 0, end);
    }
}

int tb_run(struct tc_client *c, struct tb_batch *b)
{
    if (c == NULL || b == NULL || (b->items == NULL && b->count > 0))
        return -EINVAL;
    if (b->count == 0)
        return 0;
    struct entry *e = calloc(b->count, sizeof *e);
    struct tb_item **at = calloc(TJ_SOURCES_MAX, sizeof *at);
    if (e == NULL || at == NULL) {
        free(e);
        free(at);
        return -ENOMEM;
    }
    for (size_t i = 0; i < b->count; i++) {
        struct tb_item *it = &b->items[i];
        it->done = it->asked = false;
        it->landed[0] = '\0';
        const char *slash = it->source != NULL ? strrchr(it->source, '/') : NULL;
        uint32_t length = slash == NULL ? 0 : slash == it->source ? 1
                                                                 : (uint32_t)(slash - it->source);
        e[i] = (struct entry){ it, it->source != NULL ? it->source : "", length, (uint32_t)i };
    }
    sort_entries(e, b->count);
    int err = 0;
    for (size_t first = 0; first < b->count && err == 0;) {
        if (asked_to_stop(b)) {
            b->was_cancelled = true;
            err = -ECANCELED;
            break;
        }
        size_t end = first + 1;
        while (end < b->count && end - first < TJ_SOURCES_MAX && same_group(&e[first], &e[end]))
            end++;
        for (size_t k = first; k < end; k++)
            at[k - first] = e[k].item;
        err = run_job(c, b, at, (uint32_t)(end - first));
        first = end;
    }
    free(e);
    free(at);
    if (err == 0 && b->was_cancelled)
        err = -ECANCELED;
    return err;
}

bool tb_free_name(const char *source, const char *dest, bool rename, char *out)
{
    char parent[FILE_PATH_MAX], target[FILE_PATH_MAX];
    path_parent(source, parent);
    bool own_folder = strcmp(parent, dest) == 0;
    if (!own_folder && !rename)
        return false;
    struct file_info info;
    bool is_folder = file_stat(source, &info) == 0 && info.type == FILE_TYPE_DIR;
    if (free_destination(dest, path_name(source), is_folder, own_folder, target) < 0)
        return false;
    snprintf(out, TJ_NAME_MAX, "%s", path_name(target));
    return true;
}
