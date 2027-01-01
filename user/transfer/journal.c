/*
 * journal.c - a transfer job in memory, its records, and reading a
 * journal back as hostile input. What and why: journal.h.
 *
 * Pure C (no system calls), so the host test and the fuzzer build it
 * with -DTRANSFER_HOST and the sanitizers.
 */
#ifdef TRANSFER_HOST
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "transfer/journal.h"

#define ERROR_MAX 4095                  /* errno values are small           */
#define DEPTH_MAX TJ_DEPTH_MAX           /* "/x" per level in 256 bytes      */

/* ------------------------------------------------------------ the rules -- */

bool tj_name_ok(const char *name)
{
    size_t n = 0;
    while (n < TJ_NAME_MAX && name[n] != '\0') {
        if (name[n] == '/')
            return false;
        n++;
    }
    if (n == 0 || n >= TJ_NAME_MAX)
        return false;
    return !(name[0] == '.' && (n == 1 || (n == 2 && name[1] == '.')));
}

bool tj_path_ok(const char *path)
{
    if (path[0] != '/')
        return false;
    size_t n = 1;
    if (path[1] == '\0')
        return true;                    /* "/" itself                       */
    /* Each part after a '/': not empty, not "." or "..". */
    size_t start = 1;
    for (;;) {
        char c = path[n];
        if (c == '/' || c == '\0') {
            size_t len = n - start;
            if (len == 0)
                return false;           /* "//" or a '/' at the end         */
            if (path[start] == '.' && (len == 1 || (len == 2 && path[start + 1] == '.')))
                return false;
            if (len >= TJ_NAME_MAX)
                return false;
            if (c == '\0')
                break;
            start = n + 1;
        }
        n++;
        if (n >= TJ_PATH_MAX)
            return false;
    }
    return true;
}

/* -------------------------------------------------------------- records -- */

/* A record is built in a line buffer, then added to j->out whole. */
struct line {
    char   text[TJ_LINE_MAX];
    size_t size;
    bool   overflow;
};

static void put_raw(struct line *l, const char *text, size_t n)
{
    if (l->size + n >= sizeof l->text) {
        l->overflow = true;
        return;
    }
    memcpy(l->text + l->size, text, n);
    l->size += n;
}

static void put_word(struct line *l, const char *word)
{
    if (l->size > 0)
        put_raw(l, " ", 1);
    put_raw(l, word, strlen(word));
}

static void put_u64(struct line *l, uint64_t v)
{
    char digits[24];
    size_t n = sizeof digits;
    digits[--n] = '\0';
    do {
        digits[--n] = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    put_word(l, digits + n);
}

static void put_i64(struct line *l, int64_t v)
{
    if (v >= 0) {
        put_u64(l, (uint64_t)v);
        return;
    }
    /* -(v + 1) + 1 avoids overflowing on INT64_MIN. */
    uint64_t magnitude = (uint64_t)(-(v + 1)) + 1;
    char digits[24];
    size_t n = sizeof digits;
    digits[--n] = '\0';
    do {
        digits[--n] = (char)('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude != 0);
    digits[--n] = '-';
    put_word(l, digits + n);
}

/* Text, escaped (journal.h): bytes below '!', '%' and DEL as %XX. */
static void put_text(struct line *l, const char *text)
{
    static const char hex[] = "0123456789ABCDEF";
    if (l->size > 0)
        put_raw(l, " ", 1);
    for (const unsigned char *p = (const unsigned char *)text; *p != '\0'; p++) {
        if (*p < '!' || *p == '%' || *p == 0x7F) {
            char e[3] = { '%', hex[*p >> 4], hex[*p & 15] };
            put_raw(l, e, 3);
        } else {
            put_raw(l, (const char *)p, 1);
        }
    }
}

/* The line, with its newline, onto j->out (when the job records). */
static void emit(struct tj_job *j, struct line *l)
{
    if (!j->recording)
        return;
    struct tj_out *o = &j->out;
    if (l->overflow) {                  /* (can't happen: TJ_LINE_MAX fits) */
        o->failed = true;
        return;
    }
    if (o->size + l->size + 1 > o->capacity) {
        size_t want = o->capacity == 0 ? 4096 : o->capacity * 2;
        while (want < o->size + l->size + 1)
            want *= 2;
        char *bigger = realloc(o->data, want);
        if (bigger == NULL) {
            o->failed = true;
            return;
        }
        o->data = bigger;
        o->capacity = want;
    }
    memcpy(o->data + o->size, l->text, l->size);
    o->size += l->size;
    o->data[o->size++] = '\n';
    o->records++;
}

void tj_out_clear(struct tj_job *j)
{
    j->out.size = 0;
    j->out.records = 0;
    j->out.failed = false;
}

/* ------------------------------------------------------------ the job ---- */

static int pool_add(struct tj_job *j, const char *name, uint32_t *offset)
{
    size_t n = strlen(name) + 1;
    if ((size_t)j->pool_size + n > TJ_POOL_MAX)
        return -E2BIG;
    if (j->pool_size + n > j->pool_capacity) {
        size_t want = j->pool_capacity == 0 ? 16384 : (size_t)j->pool_capacity * 2;
        while (want < j->pool_size + n)
            want *= 2;
        if (want > TJ_POOL_MAX)
            want = TJ_POOL_MAX;
        char *bigger = realloc(j->pool, want);
        if (bigger == NULL)
            return -ENOMEM;
        j->pool = bigger;
        j->pool_capacity = (uint32_t)want;
    }
    memcpy(j->pool + j->pool_size, name, n);
    *offset = j->pool_size;
    j->pool_size += (uint32_t)n;
    return 0;
}

static void record_job(struct tj_job *j)
{
    struct line l = { .size = 0 };
    put_word(&l, "KTJ");
    put_u64(&l, 1);
    emit(j, &l);
    l.size = 0;
    put_word(&l, "job");
    put_u64(&l, j->op);
    put_u64(&l, j->conflict);
    put_u64(&l, j->flags);
    put_u64(&l, j->id);
    put_text(&l, j->dest);
    emit(j, &l);
}

int tj_init(struct tj_job *j, enum tj_op op, enum tj_conflict conflict, uint32_t flags,
            uint64_t id, const char *dest, bool record)
{
    memset(j, 0, sizeof *j);
    if (op < TJ_COPY || op > TJ_CHECK || (unsigned)conflict > TJ_SKIP ||
        (flags & ~TJ_FLAGS_KNOWN) != 0 || strlen(dest) >= TJ_PATH_MAX || !tj_path_ok(dest))
        return -EINVAL;
    /* The Trash flags: the Trash only on a move or a delete, Restore only
     * on a move, never both; into or out of the Trash keeps both names. */
    if (((flags & TJ_TRASH) && op == TJ_COPY) || ((flags & TJ_RESTORE) && op != TJ_MOVE) ||
        ((flags & TJ_TRASH) && (flags & TJ_RESTORE)))
        return -EINVAL;
    /* The auto-delete: only a delete in the Trash. */
    if ((flags & TJ_SWEEP) && (op != TJ_DELETE || !(flags & TJ_TRASH) || (flags & TJ_UNDO)))
        return -EINVAL;
    /* Undo: a delete or a move, never into the Trash; a move back asks (a
     * taken name is left, never replaced), and so does a Restore that
     * undoes a Move to Trash (TJ_RESTORE's own rule, KEEP_BOTH, is for a
     * person's Restore: an undo puts things back under their own names). */
    if ((flags & TJ_UNDO) &&
        (op == TJ_COPY || (flags & TJ_TRASH) || (op == TJ_MOVE && conflict != TJ_ASK)))
        return -EINVAL;
    if ((flags & (TJ_TRASH | TJ_RESTORE)) && op == TJ_MOVE && conflict != TJ_KEEP_BOTH &&
        !((flags & TJ_RESTORE) && (flags & TJ_UNDO)))
        return -EINVAL;
    /* A check reads only: no flags, nothing to decide on a name, and its
     * `dest` is the list, a file (never "/"). */
    if (op == TJ_CHECK && (flags != 0 || conflict != TJ_ASK || dest[1] == '\0'))
        return -EINVAL;
    j->op = (uint8_t)op;
    j->conflict = (uint8_t)conflict;
    j->flags = flags;
    j->id = id;
    memcpy(j->dest, dest, strlen(dest) + 1);
    j->recording = record;
    record_job(j);
    if (j->out.failed) {
        tj_free(j);
        return -ENOMEM;
    }
    return 0;
}

void tj_free(struct tj_job *j)
{
    free(j->sources);
    free(j->source_as);
    free(j->source_volumes);
    free(j->items);
    free(j->pool);
    free(j->out.data);
    free(j->sums);
    free(j->olds);
    memset(j, 0, sizeof *j);
}

static void changed(struct tj_job *j, uint32_t id)
{
    if (j->on_change != NULL)
        j->on_change(j->change_arg, id);
}

void tj_clear_items(struct tj_job *j)
{
    j->count = 0;
    j->pool_size = 0;
    j->sum_count = 0;
    j->old_count = 0;
    j->walked = false;
    j->waiting = j->done = j->aside = 0;
    changed(j, TJ_NONE);
}

int tj_add_source(struct tj_job *j, const char *path)
{
    if (strlen(path) >= TJ_PATH_MAX || !tj_path_ok(path) || path[1] == '\0')
        return -EINVAL;                 /* (never "/": it has no name)       */
    if (j->count > 0)
        return -EINVAL;                 /* sources come first               */
    if (j->source_count >= TJ_SOURCES_MAX)
        return -E2BIG;
    if (j->op == TJ_CHECK && j->source_count >= 1)
        return -EINVAL;                 /* a check has one folder           */
    if (j->source_count == j->source_capacity) {
        uint32_t want = j->source_capacity == 0 ? 8 : j->source_capacity * 2;
        if (want > TJ_SOURCES_MAX)
            want = TJ_SOURCES_MAX;
        void *bigger = realloc(j->sources, (size_t)want * TJ_PATH_MAX);
        if (bigger == NULL)
            return -ENOMEM;
        j->sources = bigger;
        void *volumes = realloc(j->source_volumes, (size_t)want * TJ_VOLUME_MAX);
        if (volumes == NULL)
            return -ENOMEM;             /* (sources grown: harmless)        */
        j->source_volumes = volumes;
        void *names = realloc(j->source_as, (size_t)want * TJ_NAME_MAX);
        if (names == NULL)
            return -ENOMEM;             /* (the others grown: harmless)     */
        j->source_as = names;
        j->source_capacity = want;
    }
    j->source_volumes[j->source_count][0] = '\0';
    j->source_as[j->source_count][0] = '\0';
    memcpy(j->sources[j->source_count++], path, strlen(path) + 1);
    struct line l = { .size = 0 };
    put_word(&l, "src");
    put_text(&l, path);
    emit(j, &l);
    return 0;
}

int tj_add_item(struct tj_job *j, uint32_t parent, uint32_t top, enum tj_kind kind,
                uint64_t size, int64_t mtime, const char *name, uint32_t *id_out)
{
    if (j->walked || kind < TJ_FILE || kind > TJ_LINK || !tj_name_ok(name) ||
        top >= j->source_count)
        return -EINVAL;
    if (parent != TJ_NONE &&
        (parent >= j->count || j->items[parent].kind != TJ_DIR || j->items[parent].top != top))
        return -EINVAL;
    if (j->count >= TJ_ITEMS_MAX)
        return -E2BIG;
    if (j->count == j->capacity) {
        uint32_t want = j->capacity == 0 ? 256 : j->capacity * 2;
        if (want > TJ_ITEMS_MAX)
            want = TJ_ITEMS_MAX;
        struct tj_item *bigger = realloc(j->items, (size_t)want * sizeof *bigger);
        if (bigger == NULL)
            return -ENOMEM;
        j->items = bigger;
        j->capacity = want;
    }
    uint32_t offset;
    int err = pool_add(j, name, &offset);
    if (err < 0)
        return err;
    uint32_t id = j->count++;
    j->items[id] = (struct tj_item){
        .parent = parent, .top = top, .name = offset, .dest_name = offset,
        .size = size, .mtime = mtime, .kind = (uint8_t)kind, .state = TJ_WAITING,
        .sum = TJ_NONE,
    };
    j->waiting++;
    if (id_out != NULL)
        *id_out = id;
    changed(j, id);                     /* (a new item: its owner may mirror it) */
    struct line l = { .size = 0 };
    put_word(&l, "item");
    put_u64(&l, parent);
    put_u64(&l, top);
    put_u64(&l, kind);
    put_u64(&l, size);
    put_i64(&l, mtime);
    put_text(&l, name);
    emit(j, &l);
    return 0;
}

int tj_set_who(struct tj_job *j, uint32_t uid, uint32_t agent)
{
    if (j->who_set || j->source_count > 0)
        return -EINVAL;                 /* once, before the sources         */
    j->who_uid = uid;
    j->who_agent = agent;
    j->who_set = true;
    struct line l = { .size = 0 };
    put_word(&l, "who");
    put_u64(&l, uid);
    put_u64(&l, agent);
    emit(j, &l);
    return 0;
}

int tj_set_volume(struct tj_job *j, uint32_t index, const char *text)
{
    size_t n = strlen(text);
    if (n == 0 || n >= TJ_VOLUME_MAX || (index != TJ_NONE && index >= j->source_count))
        return -EINVAL;
    memcpy(index == TJ_NONE ? j->dest_volume : j->source_volumes[index], text, n + 1);
    struct line l = { .size = 0 };
    put_word(&l, "vol");
    put_u64(&l, index);
    put_text(&l, text);
    emit(j, &l);
    return 0;
}

int tj_set_tried(struct tj_job *j, uint32_t id)
{
    if (id >= j->count || j->items[id].state != TJ_WAITING)
        return -EINVAL;
    j->items[id].tried = true;
    struct line l = { .size = 0 };
    put_word(&l, "try");
    put_u64(&l, id);
    emit(j, &l);
    return 0;
}

int tj_set_walked(struct tj_job *j)
{
    if (j->walked)
        return -EINVAL;
    j->walked = true;
    struct line l = { .size = 0 };
    put_word(&l, "walked");
    emit(j, &l);
    changed(j, TJ_WALKED);
    return 0;
}

/* Leave state `from` for `to`, keeping the counts. */
static void move_state(struct tj_job *j, struct tj_item *it, uint8_t to)
{
    uint32_t *count[] = { &j->waiting, &j->done, &j->aside };
    (*count[it->state])--;
    (*count[to])++;
    it->state = to;
}

int tj_set_done(struct tj_job *j, uint32_t id, uint32_t flags)
{
    /* (BY_YOU says who skipped: alone it means nothing - refused, also
     * on replay, so a journal can't plant an "Undo" on a copied file.) */
    if (id >= j->count || j->items[id].state != TJ_WAITING || flags == 0 ||
        (flags & ~TJ_DONE_KNOWN) != 0 ||
        ((flags & TJ_DONE_BY_YOU) != 0 && (flags & TJ_DONE_SKIPPED) == 0))
        return -EINVAL;
    struct tj_item *it = &j->items[id];
    move_state(j, it, TJ_DONE);
    it->done = (uint8_t)flags;
    it->tried = false;
    it->reason = TJ_REASON_NONE;
    it->decision = TJ_DECIDE_NONE;
    it->error = 0;
    struct line l = { .size = 0 };
    put_word(&l, "done");
    put_u64(&l, id);
    put_u64(&l, flags);
    emit(j, &l);
    changed(j, id);
    return 0;
}

int tj_set_moved(struct tj_job *j, uint32_t id)
{
    if (j->op != TJ_MOVE || id >= j->count || j->items[id].state != TJ_DONE ||
        (j->items[id].done & TJ_DONE_MOVED))
        return -EINVAL;
    j->items[id].done |= TJ_DONE_MOVED;
    struct line l = { .size = 0 };
    put_word(&l, "moved");
    put_u64(&l, id);
    emit(j, &l);
    return 0;
}

int tj_set_aside(struct tj_job *j, uint32_t id, enum tj_reason reason, int error,
                 uint64_t seen_size, int64_t seen_mtime)
{
    return tj_set_aside_seen(j, id, reason, error, seen_size, seen_mtime, 0);
}

int tj_set_aside_seen(struct tj_job *j, uint32_t id, enum tj_reason reason, int error,
                      uint64_t seen_size, int64_t seen_mtime, uint8_t seen_kind)
{
    if (id >= j->count || j->items[id].state != TJ_WAITING || reason < TJ_REASON_CONFLICT ||
        reason > TJ_REASON_MAX || reason == TJ_REASON_DIFFERS || error < 0 ||
        error > ERROR_MAX || seen_size > INT64_MAX || seen_kind > TJ_LINK)
        return -EINVAL;
    struct tj_item *it = &j->items[id];
    move_state(j, it, TJ_ASIDE);
    it->reason = (uint8_t)reason;
    it->error = (int16_t)error;
    it->decision = TJ_DECIDE_NONE;
    it->seen_size = seen_size;
    it->seen_mtime = seen_mtime;
    it->seen_kind = seen_kind;
    struct line l = { .size = 0 };
    put_word(&l, "aside");
    put_u64(&l, id);
    put_u64(&l, reason);
    put_u64(&l, (uint64_t)error);
    put_u64(&l, seen_size);
    put_i64(&l, seen_mtime);
    put_u64(&l, seen_kind);
    emit(j, &l);
    changed(j, id);
    return 0;
}

int tj_set_decision(struct tj_job *j, uint32_t id, enum tj_decision decision)
{
    if (id >= j->count || j->items[id].state != TJ_ASIDE || decision < TJ_DECIDE_RETRY ||
        decision > TJ_DECIDE_MAX)
        return -EINVAL;
    struct tj_item *it = &j->items[id];
    move_state(j, it, TJ_WAITING);
    it->decision = (uint8_t)decision;
    it->tries = 0;
    struct line l = { .size = 0 };
    put_word(&l, "decide");
    put_u64(&l, id);
    put_u64(&l, decision);
    emit(j, &l);
    changed(j, id);
    return 0;
}

int tj_unskip(struct tj_job *j, uint32_t id)
{
    const uint8_t by_you = TJ_DONE_SKIPPED | TJ_DONE_BY_YOU;
    if (j->ended != 0 || id >= j->count || j->items[id].state != TJ_DONE ||
        j->items[id].done != by_you || j->items[id].kind == TJ_DIR)
        return -EINVAL;
    struct tj_item *it = &j->items[id];
    move_state(j, it, TJ_WAITING);
    it->done = 0;
    it->tries = 0;
    struct line l = { .size = 0 };
    put_word(&l, "unskip");
    put_u64(&l, id);
    emit(j, &l);
    changed(j, id);
    return 0;
}

int tj_set_later(struct tj_job *j, uint32_t id)
{
    if (j->ended != 0 || id >= j->count || j->items[id].state != TJ_WAITING ||
        j->items[id].kind == TJ_DIR)
        return -EINVAL;
    if (j->items[id].later)
        return 0;                       /* (sent before: one record is enough) */
    j->items[id].later = true;
    struct line l = { .size = 0 };
    put_word(&l, "later");
    put_u64(&l, id);
    emit(j, &l);
    return 0;
}

int tj_set_source_name(struct tj_job *j, uint32_t index, const char *name)
{
    if (j->op == TJ_DELETE || j->op == TJ_CHECK || j->count > 0 || j->walked ||
        index >= j->source_count ||
        !tj_name_ok(name) || j->source_as[index][0] != '\0')
        return -EINVAL;
    memcpy(j->source_as[index], name, strlen(name) + 1);
    struct line l = { .size = 0 };
    put_word(&l, "as");
    put_u64(&l, index);
    put_text(&l, name);
    emit(j, &l);
    return 0;
}

int tj_set_dest_name(struct tj_job *j, uint32_t id, const char *name)
{
    if (id >= j->count || !tj_name_ok(name))
        return -EINVAL;
    uint32_t offset;
    int err = pool_add(j, name, &offset);
    if (err < 0)
        return err;
    j->items[id].dest_name = offset;
    j->items[id].tried = false;         /* a new name was never tried       */
    struct line l = { .size = 0 };
    put_word(&l, "name");
    put_u64(&l, id);
    put_text(&l, name);
    emit(j, &l);
    changed(j, id);                     /* (its owner shows the new name)   */
    return 0;
}

int tj_set_end(struct tj_job *j, enum tj_end end)
{
    if (j->ended != 0 || (end != TJ_END_FINISHED && end != TJ_END_CANCELLED))
        return -EINVAL;
    j->ended = (uint8_t)end;
    struct line l = { .size = 0 };
    put_word(&l, "end");
    put_u64(&l, end);
    emit(j, &l);
    return 0;
}

int tj_set_failed(struct tj_job *j, int error)
{
    if (j->ended != 0 || error <= 0 || error > ERROR_MAX)
        return -EINVAL;
    j->ended = TJ_END_FAILED;
    j->end_error = (int16_t)error;
    struct line l = { .size = 0 };
    put_word(&l, "end");
    put_u64(&l, TJ_END_FAILED);
    put_u64(&l, (uint64_t)error);
    emit(j, &l);
    return 0;
}

static void put_hex(struct line *l, const uint8_t *bytes, size_t n)
{
    static const char digits[] = "0123456789abcdef";
    char text[2 * TJ_SUM_SIZE + 1];
    for (size_t i = 0; i < n; i++) {
        text[2 * i] = digits[bytes[i] >> 4];
        text[2 * i + 1] = digits[bytes[i] & 15];
    }
    text[2 * n] = '\0';
    put_word(l, text);
}

int tj_set_sum(struct tj_job *j, uint32_t id, const uint8_t sum[TJ_SUM_SIZE])
{
    if (id >= j->count || j->items[id].kind != TJ_FILE || j->items[id].sum != TJ_NONE)
        return -EINVAL;
    if (j->sum_count == j->sum_capacity) {
        uint32_t want = j->sum_capacity == 0 ? 64 : j->sum_capacity * 2;
        if (want > TJ_ITEMS_MAX)
            want = TJ_ITEMS_MAX;
        if (want <= j->sum_count)
            return -E2BIG;
        void *bigger = realloc(j->sums, (size_t)want * TJ_SUM_SIZE);
        if (bigger == NULL)
            return -ENOMEM;
        j->sums = bigger;
        j->sum_capacity = want;
    }
    memcpy(j->sums[j->sum_count], sum, TJ_SUM_SIZE);
    j->items[id].sum = j->sum_count++;
    struct line l = { .size = 0 };
    put_word(&l, "sum");
    put_u64(&l, id);
    put_hex(&l, sum, TJ_SUM_SIZE);
    emit(j, &l);
    return 0;
}

int tj_set_keep(struct tj_job *j, uint32_t id)
{
    if (!(j->flags & TJ_UNDO) || j->op != TJ_MOVE || id >= j->count ||
        j->items[id].kind != TJ_DIR || j->items[id].keep)
        return -EINVAL;
    j->items[id].keep = true;
    struct line l = { .size = 0 };
    put_word(&l, "keep");
    put_u64(&l, id);
    emit(j, &l);
    return 0;
}

int tj_set_undoes(struct tj_job *j, uint64_t job)
{
    if (!(j->flags & TJ_UNDO) || job == 0 || job == j->id || j->undoes != 0 || j->ended != 0)
        return -EINVAL;
    j->undoes = job;
    struct line l = { .size = 0 };
    put_word(&l, "undoes");
    put_u64(&l, job);
    emit(j, &l);
    return 0;
}

int tj_set_undone(struct tj_job *j, uint64_t by)
{
    if (j->ended == 0 || by == 0 || by == j->id || j->undone_by != 0)
        return -EINVAL;
    j->undone_by = by;
    struct line l = { .size = 0 };
    put_word(&l, "undone");
    put_u64(&l, by);
    emit(j, &l);
    return 0;
}

const uint8_t *tj_sum(const struct tj_job *j, uint32_t id)
{
    return id < j->count && j->items[id].sum != TJ_NONE ? j->sums[j->items[id].sum] : NULL;
}

int tj_set_old(struct tj_job *j, uint32_t id, const char *name)
{
    /* A job's own: a file it replaced. An undo's: given when it is made,
     * the file to put back from the Trash once this item has gone. */
    bool undo = j->flags & TJ_UNDO;
    if (id >= j->count || !tj_name_ok(name) || j->items[id].has_old ||
        (undo ? j->items[id].kind == TJ_DIR
              : j->items[id].state != TJ_DONE || !(j->items[id].done & TJ_DONE_REPLACED)))
        return -EINVAL;
    if (j->old_count == j->old_capacity) {
        uint32_t want = j->old_capacity == 0 ? 16 : j->old_capacity * 2;
        if (want > TJ_ITEMS_MAX)
            want = TJ_ITEMS_MAX;
        if (want <= j->old_count)
            return -E2BIG;
        struct tj_old *bigger = realloc(j->olds, (size_t)want * sizeof *bigger);
        if (bigger == NULL)
            return -ENOMEM;
        j->olds = bigger;
        j->old_capacity = want;
    }
    uint32_t offset;
    int err = pool_add(j, name, &offset);
    if (err < 0)
        return err;
    if (j->old_count > 0 && id < j->olds[j->old_count - 1].id)
        j->olds_unsorted = true;        /* (put right at the end of a replay) */
    j->olds[j->old_count++] = (struct tj_old){ id, offset };
    j->items[id].has_old = true;
    struct line l = { .size = 0 };
    put_word(&l, "old");
    put_u64(&l, id);
    put_text(&l, name);
    emit(j, &l);
    return 0;
}

/* O(1) for most items (has_old), O(log n) for the rest: called per item
 * by the undo planner, and a journal may name a million old files (the
 * fresh review found the scan quadratic). */
const char *tj_old_name(const struct tj_job *j, uint32_t id)
{
    if (id >= j->count || !j->items[id].has_old)
        return NULL;
    if (!j->olds_unsorted) {
        uint32_t lo = 0, hi = j->old_count;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (j->olds[mid].id < id)
                lo = mid + 1;
            else
                hi = mid;
        }
        return lo < j->old_count && j->olds[lo].id == id ? j->pool + j->olds[lo].name : NULL;
    }
    for (uint32_t i = 0; i < j->old_count; i++)
        if (j->olds[i].id == id)
            return j->pool + j->olds[i].name;
    return NULL;
}

/* Sorted once a replay is done (ids are unique: tj_set_old). A heap
 * sort: in place, O(n log n), and Kovalen's libc has no qsort. */
static void sift_down(struct tj_old *o, uint32_t at, uint32_t n)
{
    for (;;) {
        uint32_t big = at, l = 2 * at + 1, r = l + 1;
        if (l < n && o[l].id > o[big].id)
            big = l;
        if (r < n && o[r].id > o[big].id)
            big = r;
        if (big == at)
            return;
        struct tj_old t = o[at];
        o[at] = o[big];
        o[big] = t;
        at = big;
    }
}

static void olds_sort(struct tj_job *j)
{
    uint32_t n = j->old_count;
    if (j->olds_unsorted && n > 1) {
        for (uint32_t i = n / 2; i-- > 0;)
            sift_down(j->olds, i, n);
        for (uint32_t end = n - 1; end > 0; end--) {
            struct tj_old t = j->olds[0];
            j->olds[0] = j->olds[end];
            j->olds[end] = t;
            sift_down(j->olds, 0, end);
        }
    }
    j->olds_unsorted = false;
}

int tj_set_left(struct tj_job *j, uint32_t id, enum tj_reason reason, int error)
{
    /* An undo's (anything it left) or a check's (a file not as the list
     * says, or missing): DIFFERS is a check's alone. */
    bool check = j->op == TJ_CHECK;
    if ((!(j->flags & TJ_UNDO) && !check) || id >= j->count ||
        j->items[id].state != TJ_WAITING || reason < TJ_REASON_CONFLICT ||
        reason > TJ_REASON_MAX || (reason == TJ_REASON_DIFFERS && !check) || error < 0 ||
        error > ERROR_MAX)
        return -EINVAL;
    struct tj_item *it = &j->items[id];
    move_state(j, it, TJ_DONE);
    it->done = TJ_DONE_SKIPPED;
    it->tried = false;
    it->reason = (uint8_t)reason;
    it->decision = TJ_DECIDE_NONE;
    it->error = (int16_t)error;
    struct line l = { .size = 0 };
    put_word(&l, "left");
    put_u64(&l, id);
    put_u64(&l, reason);
    put_u64(&l, (uint64_t)error);
    emit(j, &l);
    changed(j, id);
    return 0;
}

const char *tj_name(const struct tj_job *j, uint32_t id)
{
    return id < j->count ? j->pool + j->items[id].name : "";
}

const char *tj_dest_name(const struct tj_job *j, uint32_t id)
{
    return id < j->count ? j->pool + j->items[id].dest_name : "";
}

/* `base`, then "/" and the names of the chain below the top item (or
 * from the top item, when `with_top`). */
static int build_path(const struct tj_job *j, uint32_t id, const char *base, bool dest,
                      bool with_top, char *out, size_t size)
{
    if (id >= j->count)
        return -EINVAL;
    uint32_t chain[DEPTH_MAX];
    size_t depth = 0;
    for (uint32_t at = id; at != TJ_NONE; at = j->items[at].parent) {
        if (j->items[at].parent == TJ_NONE && !with_top)
            break;
        if (depth == DEPTH_MAX)
            return -ENAMETOOLONG;
        chain[depth++] = at;
    }
    size_t n = strlen(base);
    if (n >= size)
        return -ENAMETOOLONG;
    memcpy(out, base, n + 1);
    while (depth > 0) {
        uint32_t at = chain[--depth];
        const char *name = j->pool + (dest ? j->items[at].dest_name : j->items[at].name);
        size_t len = strlen(name);
        bool slash = !(n == 1 && out[0] == '/');    /* "/" + name, not "//"  */
        if (n + slash + len >= size)
            return -ENAMETOOLONG;
        if (slash)
            out[n++] = '/';
        memcpy(out + n, name, len + 1);
        n += len;
    }
    return 0;
}

int tj_source_path(const struct tj_job *j, uint32_t id, char *out, size_t size)
{
    if (id >= j->count)
        return -EINVAL;
    /* The source path names the top item itself. */
    return build_path(j, id, j->sources[j->items[id].top], false, false, out, size);
}

int tj_dest_path(const struct tj_job *j, uint32_t id, char *out, size_t size)
{
    return build_path(j, id, j->dest, true, true, out, size);
}

/* ------------------------------------------------------- the whole job -- */

static void record_state(struct tj_job *j, uint32_t id)
{
    const struct tj_item *it = &j->items[id];
    struct line l = { .size = 0 };
    if (it->state == TJ_DONE && it->reason != TJ_REASON_NONE) {
        put_word(&l, "left");           /* (an undo's: its reason kept)     */
        put_u64(&l, id);
        put_u64(&l, it->reason);
        put_u64(&l, (uint64_t)(it->error >= 0 ? it->error : 0));
        emit(j, &l);
        return;
    }
    if (it->state == TJ_DONE) {
        put_word(&l, "done");
        put_u64(&l, id);
        put_u64(&l, it->done);
        emit(j, &l);
        return;
    }
    /* `try` first: it is only taken by an item still waiting (replay
     * refuses it once the item is set aside). */
    if (it->tried) {
        put_word(&l, "try");
        put_u64(&l, id);
        emit(j, &l);
        l.size = 0;
    }
    if (it->state == TJ_ASIDE || it->decision != TJ_DECIDE_NONE) {
        put_word(&l, "aside");
        put_u64(&l, id);
        put_u64(&l, it->reason != TJ_REASON_NONE ? it->reason : TJ_REASON_ERROR);
        put_u64(&l, (uint64_t)(it->error >= 0 ? it->error : 0));
        put_u64(&l, it->seen_size);
        put_i64(&l, it->seen_mtime);
        put_u64(&l, it->seen_kind);
        emit(j, &l);
    }
    if (it->decision != TJ_DECIDE_NONE) {
        l.size = 0;
        put_word(&l, "decide");
        put_u64(&l, id);
        put_u64(&l, it->decision);
        emit(j, &l);
    }
    /* Last: only a file still to do (replay takes it from no other). */
    if (it->later && it->state == TJ_WAITING) {
        l.size = 0;
        put_word(&l, "later");
        put_u64(&l, id);
        emit(j, &l);
    }
}

int tj_write_all(struct tj_job *j)
{
    bool was = j->recording;
    j->recording = true;
    tj_out_clear(j);
    record_job(j);
    if (j->who_set) {
        struct line l = { .size = 0 };
        put_word(&l, "who");
        put_u64(&l, j->who_uid);
        put_u64(&l, j->who_agent);
        emit(j, &l);
    }
    for (uint32_t s = 0; s < j->source_count; s++) {
        struct line l = { .size = 0 };
        put_word(&l, "src");
        put_text(&l, j->sources[s]);
        emit(j, &l);
    }
    for (uint32_t s = 0; s < j->source_count; s++) {
        if (j->source_as[s][0] == '\0')
            continue;
        struct line l = { .size = 0 };
        put_word(&l, "as");
        put_u64(&l, s);
        put_text(&l, j->source_as[s]);
        emit(j, &l);
    }
    for (uint32_t s = 0; s <= j->source_count; s++) {
        const char *v = s < j->source_count ? j->source_volumes[s] : j->dest_volume;
        if (v[0] == '\0')
            continue;
        struct line l = { .size = 0 };
        put_word(&l, "vol");
        put_u64(&l, s < j->source_count ? s : TJ_NONE);
        put_text(&l, v);
        emit(j, &l);
    }
    for (uint32_t id = 0; id < j->count; id++) {
        const struct tj_item *it = &j->items[id];
        struct line l = { .size = 0 };
        put_word(&l, "item");
        put_u64(&l, it->parent);
        put_u64(&l, it->top);
        put_u64(&l, it->kind);
        put_u64(&l, it->size);
        put_i64(&l, it->mtime);
        put_text(&l, j->pool + it->name);
        emit(j, &l);
        if (it->dest_name != it->name) {
            l.size = 0;
            put_word(&l, "name");
            put_u64(&l, id);
            put_text(&l, j->pool + it->dest_name);
            emit(j, &l);
        }
    }
    if (j->walked) {
        struct line l = { .size = 0 };
        put_word(&l, "walked");
        emit(j, &l);
    }
    for (uint32_t id = 0; id < j->count; id++) {
        if (j->items[id].sum == TJ_NONE)
            continue;
        struct line l = { .size = 0 };
        put_word(&l, "sum");
        put_u64(&l, id);
        put_hex(&l, j->sums[j->items[id].sum], TJ_SUM_SIZE);
        emit(j, &l);
    }
    for (uint32_t id = 0; id < j->count; id++) {
        if (!j->items[id].keep)
            continue;
        struct line l = { .size = 0 };
        put_word(&l, "keep");
        put_u64(&l, id);
        emit(j, &l);
    }
    if (j->undoes != 0) {
        struct line l = { .size = 0 };
        put_word(&l, "undoes");
        put_u64(&l, j->undoes);
        emit(j, &l);
    }
    for (uint32_t id = 0; id < j->count; id++)
        record_state(j, id);
    for (uint32_t i = 0; i < j->old_count; i++) {
        struct line l = { .size = 0 };
        put_word(&l, "old");
        put_u64(&l, j->olds[i].id);
        put_text(&l, j->pool + j->olds[i].name);
        emit(j, &l);
    }
    if (j->ended != 0) {
        struct line l = { .size = 0 };
        put_word(&l, "end");
        put_u64(&l, j->ended);
        if (j->ended == TJ_END_FAILED)
            put_u64(&l, (uint64_t)j->end_error);
        emit(j, &l);
    }
    if (j->undone_by != 0) {
        struct line l = { .size = 0 };
        put_word(&l, "undone");
        put_u64(&l, j->undone_by);
        emit(j, &l);
    }
    j->recording = was;
    return j->out.failed ? -ENOMEM : 0;
}

/* --------------------------------------------------------- reading back -- */

#define WORDS_MAX 8

/* Split a line (no newline, NUL-terminated) at single spaces. */
static int split(char *line, char *words[WORDS_MAX])
{
    int n = 0;
    char *p = line;
    for (;;) {
        if (n == WORDS_MAX || *p == ' ' || *p == '\0')
            return -1;                  /* too many, or an empty word       */
        words[n++] = p;
        while (*p != ' ' && *p != '\0')
            p++;
        if (*p == '\0')
            return n;
        *p++ = '\0';
    }
}

static bool read_u64(const char *s, uint64_t max, uint64_t *out)
{
    if (*s == '\0')
        return false;
    uint64_t v = 0;
    for (; *s != '\0'; s++) {
        if (*s < '0' || *s > '9')
            return false;
        uint64_t digit = (uint64_t)(*s - '0');
        if (v > (max - digit) / 10)
            return false;
        v = v * 10 + digit;
    }
    *out = v;
    return true;
}

static bool read_i64(const char *s, int64_t *out)
{
    uint64_t v;
    if (*s == '-') {
        /* Down to INT64_MIN, whose magnitude is INT64_MAX + 1. */
        if (!read_u64(s + 1, (uint64_t)INT64_MAX + 1, &v) || v == 0)
            return false;
        *out = v == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)v;
        return true;
    }
    if (!read_u64(s, INT64_MAX, &v))
        return false;
    *out = (int64_t)v;
    return true;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

/* Undo the escaping into `out` (`size` bytes, with its '\0'). False for a
 * bad %XX, a NUL, or too long. */
static bool read_text(const char *s, char *out, size_t size)
{
    size_t n = 0;
    while (*s != '\0') {
        unsigned char c;
        if (*s == '%') {
            int hi = hex_digit(s[1]), lo = hi < 0 ? -1 : hex_digit(s[2]);
            if (lo < 0)
                return false;
            c = (unsigned char)(hi << 4 | lo);
            s += 3;
        } else {
            c = (unsigned char)*s++;
        }
        if (c == '\0' || n + 1 >= size)
            return false;
        out[n++] = (char)c;
    }
    out[n] = '\0';
    return true;
}

/* One record into `j`. 0, or -EINVAL / -E2BIG / -ENOMEM. */
static int apply(struct tj_job *j, char *line, uint32_t number)
{
    char *w[WORDS_MAX];
    int n = split(line, w);
    if (n < 1)
        return -EINVAL;
    uint64_t a, b, c, d;
    int64_t t;
    char text[TJ_PATH_MAX];
    if (number == 1)
        return n == 2 && strcmp(w[0], "KTJ") == 0 && strcmp(w[1], "1") == 0 ? 0 : -EINVAL;
    if (number == 2) {
        if (n != 6 || strcmp(w[0], "job") != 0 || !read_u64(w[1], TJ_CHECK, &a) ||
            !read_u64(w[2], TJ_SKIP, &b) || !read_u64(w[3], TJ_FLAGS_KNOWN, &c) ||
            !read_u64(w[4], UINT64_MAX, &d) || !read_text(w[5], text, sizeof text))
            return -EINVAL;
        return tj_init(j, (enum tj_op)a, (enum tj_conflict)b, (uint32_t)c, d, text, false);
    }
    if (strcmp(w[0], "who") == 0) {
        if (n != 3 || !read_u64(w[1], UINT32_MAX, &a) || !read_u64(w[2], UINT32_MAX, &b))
            return -EINVAL;
        return tj_set_who(j, (uint32_t)a, (uint32_t)b);
    }
    if (strcmp(w[0], "vol") == 0) {
        if (n != 3 || !read_u64(w[1], UINT32_MAX, &a) || !read_text(w[2], text, TJ_VOLUME_MAX))
            return -EINVAL;
        return tj_set_volume(j, (uint32_t)a, text);
    }
    if (strcmp(w[0], "try") == 0) {
        if (n != 2 || !read_u64(w[1], UINT32_MAX, &a))
            return -EINVAL;
        return tj_set_tried(j, (uint32_t)a);
    }
    if (strcmp(w[0], "src") == 0) {
        if (n != 2 || !read_text(w[1], text, sizeof text))
            return -EINVAL;
        return tj_add_source(j, text);
    }
    if (strcmp(w[0], "as") == 0) {
        if (n != 3 || !read_u64(w[1], UINT32_MAX, &a) || !read_text(w[2], text, TJ_NAME_MAX))
            return -EINVAL;
        return tj_set_source_name(j, (uint32_t)a, text);
    }
    if (strcmp(w[0], "item") == 0) {
        if (n != 7 || !read_u64(w[1], UINT32_MAX, &a) || !read_u64(w[2], UINT32_MAX, &b) ||
            !read_u64(w[3], TJ_LINK, &c) || !read_u64(w[4], INT64_MAX, &d) ||
            !read_i64(w[5], &t) || !read_text(w[6], text, TJ_NAME_MAX))
            return -EINVAL;
        return tj_add_item(j, (uint32_t)a, (uint32_t)b, (enum tj_kind)c, d, t, text, NULL);
    }
    if (strcmp(w[0], "walked") == 0)
        return n == 1 ? tj_set_walked(j) : -EINVAL;
    if (strcmp(w[0], "done") == 0) {
        if (n != 3 || !read_u64(w[1], UINT32_MAX, &a) || !read_u64(w[2], TJ_DONE_KNOWN, &b))
            return -EINVAL;
        return tj_set_done(j, (uint32_t)a, (uint32_t)b);
    }
    if (strcmp(w[0], "moved") == 0) {
        if (n != 2 || !read_u64(w[1], UINT32_MAX, &a))
            return -EINVAL;
        return tj_set_moved(j, (uint32_t)a);
    }
    if (strcmp(w[0], "aside") == 0) {
        /* 7 fields; 6 in a journal written before K815 (kind not known). */
        uint64_t kind = 0;
        if ((n != 6 && n != 7) || !read_u64(w[1], UINT32_MAX, &a) ||
            !read_u64(w[2], TJ_REASON_MAX, &b) || !read_u64(w[3], ERROR_MAX, &c) ||
            !read_u64(w[4], INT64_MAX, &d) || !read_i64(w[5], &t) ||
            (n == 7 && !read_u64(w[6], TJ_LINK, &kind)))
            return -EINVAL;
        return tj_set_aside_seen(j, (uint32_t)a, (enum tj_reason)b, (int)c, d, t, (uint8_t)kind);
    }
    if (strcmp(w[0], "decide") == 0) {
        if (n != 3 || !read_u64(w[1], UINT32_MAX, &a) || !read_u64(w[2], TJ_DECIDE_MAX, &b))
            return -EINVAL;
        return tj_set_decision(j, (uint32_t)a, (enum tj_decision)b);
    }
    if (strcmp(w[0], "unskip") == 0) {
        if (n != 2 || !read_u64(w[1], UINT32_MAX, &a))
            return -EINVAL;
        return tj_unskip(j, (uint32_t)a);
    }
    if (strcmp(w[0], "later") == 0) {
        if (n != 2 || !read_u64(w[1], UINT32_MAX, &a))
            return -EINVAL;
        return tj_set_later(j, (uint32_t)a);
    }
    if (strcmp(w[0], "name") == 0) {
        if (n != 3 || !read_u64(w[1], UINT32_MAX, &a) || !read_text(w[2], text, TJ_NAME_MAX))
            return -EINVAL;
        return tj_set_dest_name(j, (uint32_t)a, text);
    }
    if (strcmp(w[0], "sum") == 0) {
        uint8_t sum[TJ_SUM_SIZE];
        if (n != 3 || !read_u64(w[1], UINT32_MAX, &a) || strlen(w[2]) != 2 * TJ_SUM_SIZE)
            return -EINVAL;
        for (size_t i = 0; i < TJ_SUM_SIZE; i++) {
            int hi = hex_digit(w[2][2 * i]), lo = hex_digit(w[2][2 * i + 1]);
            if (hi < 0 || lo < 0)
                return -EINVAL;
            sum[i] = (uint8_t)(hi << 4 | lo);
        }
        return tj_set_sum(j, (uint32_t)a, sum);
    }
    if (strcmp(w[0], "old") == 0) {
        if (n != 3 || !read_u64(w[1], UINT32_MAX, &a) || !read_text(w[2], text, TJ_NAME_MAX))
            return -EINVAL;
        return tj_set_old(j, (uint32_t)a, text);
    }
    if (strcmp(w[0], "keep") == 0) {
        if (n != 2 || !read_u64(w[1], UINT32_MAX, &a))
            return -EINVAL;
        return tj_set_keep(j, (uint32_t)a);
    }
    if (strcmp(w[0], "undoes") == 0 || strcmp(w[0], "undone") == 0) {
        if (n != 2 || !read_u64(w[1], UINT64_MAX, &a))
            return -EINVAL;
        return strcmp(w[0], "undoes") == 0 ? tj_set_undoes(j, a) : tj_set_undone(j, a);
    }
    if (strcmp(w[0], "left") == 0) {
        if (n != 4 || !read_u64(w[1], UINT32_MAX, &a) || !read_u64(w[2], TJ_REASON_MAX, &b) ||
            !read_u64(w[3], ERROR_MAX, &c))
            return -EINVAL;
        return tj_set_left(j, (uint32_t)a, (enum tj_reason)b, (int)c);
    }
    if (strcmp(w[0], "end") == 0) {
        if (n == 3 && read_u64(w[1], TJ_END_FAILED, &a) && a == TJ_END_FAILED &&
            read_u64(w[2], ERROR_MAX, &b))
            return tj_set_failed(j, (int)b);
        if (n != 2 || !read_u64(w[1], TJ_END_CANCELLED, &a))
            return -EINVAL;
        return tj_set_end(j, (enum tj_end)a);
    }
    return -EINVAL;
}

int tj_replay(struct tj_job *j, const char *data, size_t size, bool *truncated,
              uint32_t *bad_line)
{
    memset(j, 0, sizeof *j);
    *truncated = false;
    *bad_line = 0;
    char line[TJ_LINE_MAX + 1];
    uint32_t number = 0;
    size_t at = 0;
    int err = 0;
    while (at < size) {
        number++;
        size_t end = at;
        while (end < size && data[end] != '\n' && end - at <= TJ_LINE_MAX)
            end++;
        if (end - at > TJ_LINE_MAX) {
            err = -EINVAL;
            break;
        }
        if (end == size) {              /* no newline: cut by a power cut   */
            *truncated = true;
            break;
        }
        memcpy(line, data + at, end - at);
        line[end - at] = '\0';
        if (memchr(line, '\0', end - at) != NULL) {
            err = -EINVAL;              /* a NUL inside a line              */
            break;
        }
        err = apply(j, line, number);
        if (err < 0)
            break;
        at = end + 1;
    }
    /* Fewer than the first two lines is not a journal. */
    if (err == 0 && j->dest[0] == '\0') {
        err = -EINVAL;
        if (number == 0)
            number = 1;
    }
    j->cut = *truncated;
    if (err < 0) {
        *bad_line = number;
        tj_free(j);
        return err;
    }
    olds_sort(j);
    return 0;
}
