/*
 * transfer_test.c - the transfer engine's pure parts on the host, with
 * the sanitizers (docs/TRANSFERS.md; user/transfer/journal.c, policy.c):
 * a job in memory and its paths, every record written then read back,
 * a journal cut by a power cut, every refusal of a hostile journal, and
 * every rule of tp_classify, tp_retry_delay_ms and tp_conflict.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "transfer/journal.h"
#include "transfer/policy.h"
#include "transfer/sumlist.h"

static int failures, checks;

#define CHECK(c) do {                                                         \
    checks++;                                                                 \
    if (!(c)) {                                                               \
        failures++;                                                           \
        fprintf(stderr, "transfer_test.c:%d: CHECK FAILED: %s\n", __LINE__, #c); \
    }                                                                         \
} while (0)

/* A job: /src/photos (a folder with a.jpg and sub/b.jpg) and /src/x.txt,
 * copied to /dst. */
static void build(struct tj_job *j, bool record)
{
    CHECK(tj_init(j, TJ_COPY, TJ_ASK, 0, 42, "/dst", record) == 0);
    CHECK(tj_set_who(j, 1000, 7) == 0);
    CHECK(tj_add_source(j, "/src/photos") == 0);
    CHECK(tj_add_source(j, "/src/x.txt") == 0);
    CHECK(tj_set_who(j, 1, 1) == -EINVAL);                  /* once, first */
    CHECK(tj_set_volume(j, 0, "usb0 KOVALEN 31999500288") == 0);
    CHECK(tj_set_volume(j, TJ_NONE, "sata0p1 DATA 1000204886016") == 0);
    CHECK(tj_set_volume(j, 2, "nowhere") == -EINVAL);
    CHECK(tj_set_volume(j, 0, "") == -EINVAL);
    uint32_t photos, x, a, sub, b;
    CHECK(tj_add_item(j, TJ_NONE, 0, TJ_DIR, 0, 100, "photos", &photos) == 0);
    CHECK(tj_add_item(j, TJ_NONE, 1, TJ_FILE, 5, 101, "x.txt", &x) == 0);
    CHECK(tj_add_item(j, photos, 0, TJ_FILE, 7, -3, "a.jpg", &a) == 0);
    CHECK(tj_add_item(j, photos, 0, TJ_DIR, 0, 0, "sub", &sub) == 0);
    CHECK(tj_add_item(j, sub, 0, TJ_FILE, 1ull << 40, INT64_MIN, "b c%\n.jpg", &b) == 0);
    CHECK(photos == 0 && x == 1 && a == 2 && sub == 3 && b == 4);
}

static void test_paths(void)
{
    struct tj_job j;
    build(&j, false);
    char p[TJ_PATH_MAX];
    CHECK(tj_source_path(&j, 0, p, sizeof p) == 0 && strcmp(p, "/src/photos") == 0);
    CHECK(tj_source_path(&j, 4, p, sizeof p) == 0 && strcmp(p, "/src/photos/sub/b c%\n.jpg") == 0);
    CHECK(tj_dest_path(&j, 4, p, sizeof p) == 0 && strcmp(p, "/dst/photos/sub/b c%\n.jpg") == 0);
    CHECK(tj_dest_path(&j, 1, p, sizeof p) == 0 && strcmp(p, "/dst/x.txt") == 0);
    /* Keep both: the top folder's copy is "photos (2)"; its contents follow. */
    CHECK(tj_set_dest_name(&j, 0, "photos (2)") == 0);
    CHECK(tj_dest_path(&j, 2, p, sizeof p) == 0 && strcmp(p, "/dst/photos (2)/a.jpg") == 0);
    CHECK(tj_source_path(&j, 2, p, sizeof p) == 0 && strcmp(p, "/src/photos/a.jpg") == 0);
    /* Never a cut-off path. */
    char small[12];
    CHECK(tj_dest_path(&j, 4, small, sizeof small) == -ENAMETOOLONG);
    CHECK(tj_dest_path(&j, 99, p, sizeof p) == -EINVAL);
    tj_free(&j);
    /* Into "/" itself: "/x.txt", not "//x.txt". */
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 1, "/", false) == 0);
    CHECK(tj_add_source(&j, "/a/x.txt") == 0);
    CHECK(tj_add_item(&j, TJ_NONE, 0, TJ_FILE, 1, 1, "x.txt", NULL) == 0);
    CHECK(tj_dest_path(&j, 0, p, sizeof p) == 0 && strcmp(p, "/x.txt") == 0);
    tj_free(&j);
}

static void test_rules(void)
{
    struct tj_job j;
    CHECK(tj_init(&j, 9, TJ_ASK, 0, 1, "/d", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_COPY, 9, 0, 1, "/d", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 8, 1, "/d", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 1, "d", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 1, "/d/", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 1, "/d/../e", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 1, "/d//e", false) == -EINVAL);
    build(&j, false);
    CHECK(tj_add_source(&j, "/late") == -EINVAL);           /* sources first */
    CHECK(tj_add_item(&j, 1, 1, TJ_FILE, 0, 0, "in-a-file", NULL) == -EINVAL);
    CHECK(tj_add_item(&j, 0, 1, TJ_FILE, 0, 0, "other-source", NULL) == -EINVAL);
    CHECK(tj_add_item(&j, 99, 0, TJ_FILE, 0, 0, "nowhere", NULL) == -EINVAL);
    CHECK(tj_add_item(&j, TJ_NONE, 5, TJ_FILE, 0, 0, "no-source", NULL) == -EINVAL);
    CHECK(tj_add_item(&j, 0, 0, TJ_FILE, 0, 0, "..", NULL) == -EINVAL);
    CHECK(tj_add_item(&j, 0, 0, TJ_FILE, 0, 0, "a/b", NULL) == -EINVAL);
    CHECK(tj_add_item(&j, 0, 0, TJ_FILE, 0, 0, "", NULL) == -EINVAL);
    CHECK(tj_add_item(&j, 0, 0, 7, 0, 0, "kind", NULL) == -EINVAL);
    /* States. */
    CHECK(j.waiting == 5 && j.done == 0 && j.aside == 0);
    CHECK(tj_set_done(&j, 1, TJ_DONE_CREATED) == 0);
    CHECK(tj_set_done(&j, 1, TJ_DONE_CREATED) == -EINVAL);  /* twice */
    CHECK(tj_set_aside(&j, 2, TJ_REASON_CONFLICT, 0, 5, 99) == 0);
    CHECK(tj_set_done(&j, 2, TJ_DONE_CREATED) == -EINVAL);  /* decide first */
    CHECK(tj_set_decision(&j, 3, TJ_DECIDE_SKIP) == -EINVAL);   /* not aside */
    CHECK(tj_set_decision(&j, 2, 0) == -EINVAL);
    CHECK(tj_set_decision(&j, 2, TJ_DECIDE_REPLACE) == 0);
    CHECK(j.items[2].state == TJ_WAITING && j.items[2].decision == TJ_DECIDE_REPLACE);
    CHECK(tj_set_aside(&j, 3, 0, 0, 0, 0) == -EINVAL);
    CHECK(tj_set_aside(&j, 3, TJ_REASON_ERROR, -5, 0, 0) == -EINVAL);
    CHECK(tj_set_aside(&j, 3, TJ_REASON_ERROR, 5000, 0, 0) == -EINVAL);
    CHECK(tj_set_done(&j, 3, 0) == -EINVAL);
    CHECK(tj_set_done(&j, 3, 0x80) == -EINVAL);
    CHECK(j.waiting == 4 && j.done == 1 && j.aside == 0);
    CHECK(tj_set_walked(&j) == 0 && tj_set_walked(&j) == -EINVAL);
    CHECK(tj_add_item(&j, TJ_NONE, 0, TJ_FILE, 0, 0, "after-walk", NULL) == -EINVAL);
    CHECK(tj_set_end(&j, 3) == -EINVAL);
    CHECK(tj_set_end(&j, TJ_END_FINISHED) == 0 && tj_set_end(&j, TJ_END_CANCELLED) == -EINVAL);
    tj_free(&j);
}

/* Copy `j`'s records into a buffer of their exact size (ASan sees one
 * byte past it) and replay them. */
static int replay_copy(const char *data, size_t size, struct tj_job *out, bool *truncated,
                       uint32_t *bad)
{
    char *copy = malloc(size > 0 ? size : 1);
    memcpy(copy, data, size);
    int r = tj_replay(out, copy, size, truncated, bad);
    free(copy);
    return r;
}

static bool same_job(const struct tj_job *a, const struct tj_job *b)
{
    if (a->op != b->op || a->conflict != b->conflict || a->flags != b->flags ||
        a->id != b->id || strcmp(a->dest, b->dest) != 0 || a->count != b->count ||
        a->source_count != b->source_count || a->walked != b->walked || a->ended != b->ended ||
        a->waiting != b->waiting || a->done != b->done || a->aside != b->aside ||
        a->who_set != b->who_set || a->who_uid != b->who_uid || a->who_agent != b->who_agent ||
        a->undoes != b->undoes || a->undone_by != b->undone_by ||
        strcmp(a->dest_volume, b->dest_volume) != 0)
        return false;
    for (uint32_t s = 0; s < a->source_count; s++)
        if (strcmp(a->sources[s], b->sources[s]) != 0 ||
            strcmp(a->source_volumes[s], b->source_volumes[s]) != 0)
            return false;
    for (uint32_t i = 0; i < a->count; i++) {
        const struct tj_item *x = &a->items[i], *y = &b->items[i];
        if (x->parent != y->parent || x->top != y->top || x->kind != y->kind ||
            x->size != y->size || x->mtime != y->mtime || x->state != y->state ||
            x->done != y->done || x->reason != y->reason || x->decision != y->decision ||
            x->error != y->error || x->tried != y->tried || x->keep != y->keep ||
            x->seen_size != y->seen_size ||
            x->seen_mtime != y->seen_mtime || x->seen_kind != y->seen_kind || strcmp(tj_name(a, i), tj_name(b, i)) != 0 ||
            strcmp(tj_dest_name(a, i), tj_dest_name(b, i)) != 0)
            return false;
        const uint8_t *sa = tj_sum(a, i), *sb = tj_sum(b, i);
        if ((sa == NULL) != (sb == NULL) || (sa != NULL && memcmp(sa, sb, TJ_SUM_SIZE) != 0))
            return false;
        const char *oa = tj_old_name(a, i), *ob = tj_old_name(b, i);
        if ((oa == NULL) != (ob == NULL) || (oa != NULL && strcmp(oa, ob) != 0))
            return false;
    }
    return true;
}

static void test_round_trip(void)
{
    struct tj_job j;
    build(&j, true);
    CHECK(tj_set_dest_name(&j, 1, "x (2).txt") == 0);
    CHECK(tj_set_done(&j, 1, TJ_DONE_CREATED) == 0);
    /* K815: a conflict with a folder at the destination keeps its kind. */
    CHECK(tj_set_aside_seen(&j, 2, TJ_REASON_CONFLICT, 0, 5, 99, TJ_LINK + 1) == -EINVAL);
    CHECK(tj_set_aside_seen(&j, 2, TJ_REASON_CONFLICT, 0, 5, 99, TJ_DIR) == 0);
    CHECK(j.items[2].seen_kind == TJ_DIR);
    CHECK(tj_set_aside(&j, 3, TJ_REASON_ERROR, EACCES, 0, 0) == 0);
    CHECK(tj_set_decision(&j, 3, TJ_DECIDE_RETRY) == 0);
    CHECK(tj_set_tried(&j, 4) == 0);
    CHECK(tj_set_tried(&j, 1) == -EINVAL);                  /* done already */
    CHECK(tj_set_walked(&j) == 0);
    CHECK(!j.out.failed && j.out.records > 0);

    /* The records as they were appended... */
    struct tj_job back;
    bool truncated;
    uint32_t bad;
    CHECK(replay_copy(j.out.data, j.out.size, &back, &truncated, &bad) == 0);
    CHECK(!truncated && same_job(&j, &back));
    CHECK(back.items[2].seen_kind == TJ_DIR);
    tj_free(&back);

    /* ... and the whole job written at once (a journal made smaller). */
    CHECK(tj_write_all(&j) == 0);
    CHECK(replay_copy(j.out.data, j.out.size, &back, &truncated, &bad) == 0);
    CHECK(!truncated && same_job(&j, &back));
    CHECK(back.recording == false);
    tj_free(&back);

    /* A power cut in the middle of the last record: it is ignored. */
    CHECK(replay_copy(j.out.data, j.out.size - 3, &back, &truncated, &bad) == 0);
    CHECK(truncated);
    tj_free(&back);

    /* Every prefix replays or is refused cleanly - never a crash. */
    for (size_t cut = 0; cut < j.out.size; cut++) {
        int r = replay_copy(j.out.data, cut, &back, &truncated, &bad);
        if (r == 0)
            tj_free(&back);
        else
            CHECK(bad >= 1);
    }
    tj_free(&j);
}

static void refuse(const char *text, uint32_t line)
{
    struct tj_job j;
    bool truncated;
    uint32_t bad;
    int r = replay_copy(text, strlen(text), &j, &truncated, &bad);
    if (r == 0)
        tj_free(&j);
    CHECK(r == -EINVAL);
    if (bad != line)
        fprintf(stderr, "  (refused at line %u, expected %u: %s)\n", bad, line, text);
    CHECK(bad == line);
}

static void test_hostile(void)
{
    const char *head = "KTJ 1\njob 1 0 0 7 /d\nsrc /s/a\n";
    char buf[2048];
    refuse("", 1);
    refuse("KTJ 1\n", 1);                                   /* no job line  */
    refuse("KTJ 2\njob 1 0 0 7 /d\n", 1);
    refuse("KTJ  1\n", 1);                                  /* empty word   */
    refuse("KTJ 1\njob 5 0 0 7 /d\n", 2);
    refuse("KTJ 1\njob 4 0 1 7 /d\n", 2);          /* a check takes no flags  */
    refuse("KTJ 1\njob 4 3 0 7 /d\n", 2);          /* ... nor a rule          */
    refuse("KTJ 1\njob 4 0 0 7 /\n", 2);           /* its list is a file      */
    refuse("KTJ 1\njob 4 0 0 7 /l\nsrc /a\nsrc /b\n", 4);   /* one folder */
    refuse("KTJ 1\njob 4 0 0 7 /l\nsrc /a\nas 0 x\n", 4);   /* no names   */
    {
        /* A check's result reads back: a file left as DIFFERS. */
        const char *ok = "KTJ 1\njob 4 0 0 7 /l\nsrc /a\nitem 4294967295 0 2 0 0 a\n"
                         "item 0 0 1 1 0 f\nleft 1 12 0\n";
        struct tj_job cj;
        bool cut;
        uint32_t at;
        CHECK(replay_copy(ok, strlen(ok), &cj, &cut, &at) == 0 && cj.op == TJ_CHECK &&
              cj.items[1].reason == TJ_REASON_DIFFERS && cj.items[1].state == TJ_DONE);
        tj_free(&cj);
    }
    refuse("KTJ 1\njob 1 0 0 7 d\n", 2);
    refuse("KTJ 1\njob 1 0 0 18446744073709551616 /d\n", 2);   /* > u64     */
    refuse("KTJ 1\njob 1 0 0 7 /d%2\n", 2);                 /* bad escape   */
    refuse("KTJ 1\njob 1 0 0 7 /d%00x\n", 2);               /* a NUL        */
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 -9223372036854775809 a\n", head);
    refuse(buf, 4);                                         /* < INT64_MIN  */
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 9223372036854775808 0 a\n", head);
    refuse(buf, 4);                                         /* > INT64_MAX  */
    snprintf(buf, sizeof buf, "%sitem 4294967295 1 1 5 0 a\n", head);
    refuse(buf, 4);                                         /* no source 1  */
    snprintf(buf, sizeof buf, "%sitem 0 0 1 5 0 a\n", head);
    refuse(buf, 4);                                         /* no parent 0  */
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a\nitem 0 0 1 5 0 b\n", head);
    refuse(buf, 5);                                         /* parent a file */
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 %%2E%%2E\n", head);
    refuse(buf, 4);                                         /* ".." escaped */
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a%%2Fb\n", head);
    refuse(buf, 4);                                         /* '/' escaped  */
    snprintf(buf, sizeof buf, "%sdone 0 1\n", head);
    refuse(buf, 4);                                         /* no item 0    */
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a\ndone 0 1\ndone 0 1\n", head);
    refuse(buf, 6);
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a\ndone 0 128\n", head);
    refuse(buf, 5);
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a\naside 0 12 0 0 0\n", head);   /* TJ_REASON_MAX + 1 */
    refuse(buf, 5);
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a\ndecide 0 1\n", head);
    refuse(buf, 5);                                         /* not aside    */
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a\naside 0 1 0 0 0 4\n", head);
    refuse(buf, 5);                                         /* no kind 4 (K815) */
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a\naside 0 1 0 0 0 2 9\n", head);
    refuse(buf, 5);                                         /* an 8th field */
    {
        /* K815: a journal from before it (6 fields) still reads; the kind
         * there is not known (0), the new form gives it. */
        struct tj_job j;
        bool t;
        uint32_t bad;
        snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a\naside 0 1 0 3 7\n", head);
        int r = replay_copy(buf, strlen(buf), &j, &t, &bad);
        CHECK(r == 0);
        if (r == 0) {
            CHECK(j.count == 1 && j.items[0].state == TJ_ASIDE && j.items[0].seen_kind == 0 &&
                  j.items[0].seen_size == 3);
            tj_free(&j);
        }
        snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a\naside 0 1 0 3 7 2\n", head);
        r = replay_copy(buf, strlen(buf), &j, &t, &bad);
        CHECK(r == 0);
        if (r == 0) {
            CHECK(j.count == 1 && j.items[0].seen_kind == TJ_DIR);
            tj_free(&j);
        }
    }
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a\nfrob 0\n", head);
    refuse(buf, 5);
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a b\n", head);
    refuse(buf, 4);                                         /* extra word   */
    snprintf(buf, sizeof buf, "%swalked\nwalked\n", head);
    refuse(buf, 5);
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a\nwalked\nsrc /s/b\n", head);
    refuse(buf, 6);                                         /* src late     */
    /* A line longer than any record. */
    char lng[TJ_LINE_MAX + 64];
    int n = snprintf(lng, sizeof lng, "%s", head);
    memset(lng + n, 'x', sizeof lng - (size_t)n - 2);
    lng[sizeof lng - 2] = '\n';
    lng[sizeof lng - 1] = '\0';
    refuse(lng, 4);
    /* A NUL inside a line. */
    {
        char z[] = "KTJ 1\njob 1 0 0 7 /d\nsrc /s\0x\n";
        struct tj_job j;
        bool t;
        uint32_t bad;
        CHECK(replay_copy(z, sizeof z - 1, &j, &t, &bad) == -EINVAL && bad == 3);
    }
}

static const char *words(int e)
{
    return e == EACCES ? "permission denied" : "error";
}

static void test_policy(void)
{
    CHECK(tp_classify(ENOSPC, true) == TP_JOB);
    CHECK(tp_classify(ENOSPC, false) == TP_LASTING);
    CHECK(tp_classify(EROFS, true) == TP_JOB);
    CHECK(tp_classify(ENODEV, true) == TP_JOB);
    CHECK(tp_classify(EIO, true) == TP_PASSING);
    CHECK(tp_classify(EIO, false) == TP_PASSING);
    CHECK(tp_classify(EBUSY, false) == TP_PASSING);
    CHECK(tp_classify(EACCES, true) == TP_LASTING);
    CHECK(tp_classify(EFBIG, true) == TP_LASTING);
    CHECK(tp_classify(ENOENT, false) == TP_LASTING);

    CHECK(tp_retry_delay_ms(0, 1) == 1000 && tp_retry_delay_ms(0, 2) == 4000 &&
          tp_retry_delay_ms(0, 3) == 16000 && tp_retry_delay_ms(0, 9) == 16000);
    CHECK(tp_retry_delay_ms(10, 1) == 10 && tp_retry_delay_ms(10, 3) == 160);

    struct tp_seen none = { 0 }, file_old = { TJ_FILE, 5, 100 }, file_new = { TJ_FILE, 5, 300 },
                   dir = { TJ_DIR, 0, 0 }, link = { TJ_LINK, 3, 0 };
    CHECK(tp_conflict(TJ_FILE, 5, 200, &none, TJ_ASK, 0, false, false, 1) == TP_GO);
    CHECK(tp_conflict(TJ_DIR, 0, 0, &dir, TJ_ASK, 0, false, false, 1) == TP_MERGE);
    CHECK(tp_conflict(TJ_DIR, 0, 0, &dir, TJ_REPLACE, 0, false, false, 1) == TP_MERGE);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &file_old, TJ_ASK, 0, false, false, 1) == TP_ASIDE);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &file_old, TJ_KEEP_BOTH, 0, false, false, 1) == TP_KEEP_BOTH);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &file_old, TJ_SKIP, 0, false, false, 1) == TP_SKIP);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &file_old, TJ_REPLACE, 0, false, false, 1) == TP_REPLACE);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &file_old, TJ_REPLACE_OLDER, 0, false, false, 1) == TP_REPLACE);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &file_new, TJ_REPLACE_OLDER, 0, false, false, 1) == TP_SKIP);
    /* Never a folder replaced, nor anything by a folder. */
    CHECK(tp_conflict(TJ_FILE, 5, 200, &dir, TJ_REPLACE, 0, false, false, 1) == TP_ASIDE);
    CHECK(tp_conflict(TJ_DIR, 0, 0, &file_old, TJ_REPLACE, 0, false, false, 1) == TP_ASIDE);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &dir, TJ_ASK, TJ_DECIDE_REPLACE, false, false, 1) == TP_ASIDE);
    CHECK(tp_conflict(TJ_DIR, 0, 0, &file_old, TJ_REPLACE_OLDER, 0, false, false, 1) == TP_ASIDE);
    /* A link is replaced only when the person says so. */
    CHECK(tp_conflict(TJ_FILE, 5, 200, &link, TJ_REPLACE, 0, false, false, 1) == TP_ASIDE);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &link, TJ_ASK, TJ_DECIDE_REPLACE, false, false, 1) == TP_REPLACE);
    /* Decisions win over the rule. */
    CHECK(tp_conflict(TJ_FILE, 5, 200, &file_old, TJ_SKIP, TJ_DECIDE_REPLACE, false, false, 1) == TP_REPLACE);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &file_old, TJ_REPLACE, TJ_DECIDE_SKIP, false, false, 1) == TP_SKIP);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &file_old, TJ_ASK, TJ_DECIDE_KEEP_BOTH, false, false, 1) == TP_KEEP_BOTH);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &file_old, TJ_ASK, TJ_DECIDE_RETRY, false, false, 1) == TP_ASIDE);
    /* A resume finds its own copy (same size and time)... */
    struct tp_seen mine = { TJ_FILE, 5, 200 };
    CHECK(tp_conflict(TJ_FILE, 5, 200, &mine, TJ_ASK, 0, true, false, 1) == TP_FOUND);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &mine, TJ_ASK, 0, false, false, 1) == TP_ASIDE);
    CHECK(tp_conflict(TJ_FILE, 6, 200, &mine, TJ_ASK, 0, true, false, 1) == TP_ASIDE);
    /* ... but not when the person decided. */
    CHECK(tp_conflict(TJ_FILE, 5, 200, &mine, TJ_ASK, TJ_DECIDE_KEEP_BOTH, true, false, 1) == TP_KEEP_BOTH);

    /* C2: a same-size, same-time file the job never tried is not its own. */
    CHECK(tp_conflict(TJ_FILE, 5, 200, &mine, TJ_ASK, 0, false, false, 1) == TP_ASIDE);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &mine, TJ_REPLACE_OLDER, 0, false, false, 1) == TP_SKIP);
    /* C5: the job's own file is never replaced, whatever the rule. */
    CHECK(tp_conflict(TJ_FILE, 5, 900, &file_old, TJ_REPLACE, 0, false, true, 1) == TP_ASIDE);
    CHECK(tp_conflict(TJ_FILE, 5, 900, &file_old, TJ_ASK, TJ_DECIDE_REPLACE, false, true, 1) ==
          TP_ASIDE);
    CHECK(tp_conflict(TJ_FILE, 5, 900, &file_old, TJ_ASK, TJ_DECIDE_KEEP_BOTH, false, true, 1) ==
          TP_KEEP_BOTH);
    CHECK(tp_conflict(TJ_DIR, 0, 0, &dir, TJ_ASK, 0, false, true, 1) == TP_MERGE);
    /* I2: on FAT (2 s steps) an odd-second source matches its own copy... */
    struct tp_seen fat_copy = { TJ_FILE, 5, 200 };
    CHECK(tp_conflict(TJ_FILE, 5, 201, &fat_copy, TJ_ASK, 0, true, false, 2) == TP_FOUND);
    CHECK(tp_conflict(TJ_FILE, 5, 201, &fat_copy, TJ_ASK, 0, true, false, 1) == TP_ASIDE);
    /* ... and "replace older" doesn't copy it again on every run. */
    CHECK(tp_conflict(TJ_FILE, 5, 201, &fat_copy, TJ_REPLACE_OLDER, 0, false, false, 2) == TP_SKIP);
    CHECK(tp_conflict(TJ_FILE, 5, 203, &fat_copy, TJ_REPLACE_OLDER, 0, false, false, 2) ==
          TP_REPLACE);
    CHECK(tp_same_time(-3, -4, 2) && !tp_same_time(-3, -2, 2) && tp_same_time(-1, -2, 2));
    CHECK(tp_newer(1, -1, 2) && !tp_newer(1, 0, 2));
    /* I6: "replace the older ones" is judged file by file. */
    CHECK(tp_conflict(TJ_FILE, 5, 200, &file_old, TJ_ASK, TJ_DECIDE_REPLACE_OLDER, false, false,
                      1) == TP_REPLACE);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &file_new, TJ_ASK, TJ_DECIDE_REPLACE_OLDER, false, false,
                      1) == TP_SKIP);
    CHECK(tp_conflict(TJ_FILE, 5, 200, &link, TJ_ASK, TJ_DECIDE_REPLACE_OLDER, false, false, 1) ==
          TP_ASIDE);
    CHECK(tp_decision_allowed(TJ_REASON_SAME_NAME, TJ_FILE, TJ_FILE, TJ_DECIDE_KEEP_BOTH));
    CHECK(!tp_decision_allowed(TJ_REASON_SAME_NAME, TJ_FILE, TJ_FILE, TJ_DECIDE_REPLACE));
    CHECK(!tp_decision_allowed(TJ_REASON_BAD_NAME, TJ_FILE, 0, TJ_DECIDE_RETRY));
    CHECK(tp_decision_allowed(TJ_REASON_UNREAD, TJ_DIR, 0, TJ_DECIDE_SKIP));
    CHECK(!tp_decision_allowed(TJ_REASON_UNREAD, TJ_DIR, 0, TJ_DECIDE_RETRY));
    CHECK(!tp_decision_allowed(TJ_REASON_UNREAD, TJ_DIR, 0, TJ_DECIDE_KEEP_BOTH));
    CHECK(!tp_decision_allowed(TJ_REASON_MAX + 1, TJ_DIR, 0, TJ_DECIDE_SKIP));
    CHECK(tp_decision_allowed(TJ_REASON_CONFLICT, TJ_FILE, TJ_FILE, TJ_DECIDE_REPLACE_OLDER));
    CHECK(!tp_decision_allowed(TJ_REASON_CONFLICT, TJ_FILE, TJ_LINK, TJ_DECIDE_REPLACE_OLDER));

    CHECK(tp_decision_allowed(TJ_REASON_CONFLICT, TJ_FILE, TJ_FILE, TJ_DECIDE_REPLACE));
    CHECK(!tp_decision_allowed(TJ_REASON_CONFLICT, TJ_FILE, TJ_DIR, TJ_DECIDE_REPLACE));
    CHECK(!tp_decision_allowed(TJ_REASON_CONFLICT, TJ_DIR, TJ_FILE, TJ_DECIDE_REPLACE));
    CHECK(tp_decision_allowed(TJ_REASON_CONFLICT, TJ_DIR, TJ_FILE, TJ_DECIDE_KEEP_BOTH));
    CHECK(tp_decision_allowed(TJ_REASON_ERROR, TJ_FILE, 0, TJ_DECIDE_RETRY));
    CHECK(!tp_decision_allowed(TJ_REASON_ERROR, TJ_FILE, 0, TJ_DECIDE_REPLACE));
    CHECK(!tp_decision_allowed(TJ_REASON_TOO_BIG, TJ_FILE, 0, TJ_DECIDE_RETRY));
    CHECK(tp_decision_allowed(TJ_REASON_TOO_BIG, TJ_FILE, 0, TJ_DECIDE_SKIP));
    CHECK(!tp_decision_allowed(TJ_REASON_NONE, TJ_FILE, 0, TJ_DECIDE_SKIP));

    struct tj_item a = { .state = TJ_ASIDE, .reason = TJ_REASON_CONFLICT, .kind = TJ_FILE };
    struct tj_item b = a, c = a;
    c.kind = TJ_DIR;
    CHECK(tp_similar(&a, &b) && !tp_similar(&a, &c));

    char text[200];
    tp_reason_text(TJ_REASON_ERROR, EACCES, words, text, sizeof text);
    CHECK(strcmp(text, "It couldn't be done: permission denied.") == 0);
    tp_reason_text(TJ_REASON_CONFLICT, 0, words, text, sizeof text);
    CHECK(strstr(text, "already there") != NULL);
    CHECK(strstr(tp_pause_text(ENOSPC), "full") != NULL);
}

/* A big job: the tree costs what it should, and its journal replays. */
static void test_big(void)
{
    struct tj_job j;
    CHECK(tj_init(&j, TJ_MOVE, TJ_KEEP_BOTH, TJ_VERIFY, 9, "/dst", true) == 0);
    CHECK(tj_add_source(&j, "/src/many") == 0);
    uint32_t top;
    CHECK(tj_add_item(&j, TJ_NONE, 0, TJ_DIR, 0, 0, "many", &top) == 0);
    char name[32];
    for (unsigned i = 0; i < 100000; i++) {
        snprintf(name, sizeof name, "file-%06u.dat", i);
        if (tj_add_item(&j, top, 0, TJ_FILE, i, i, name, NULL) != 0) {
            CHECK(false);
            break;
        }
    }
    CHECK(tj_set_walked(&j) == 0);
    for (uint32_t i = 1; i < j.count; i += 2)
        CHECK(tj_set_done(&j, i, TJ_DONE_CREATED) == 0);
    struct tj_job back;
    bool truncated;
    uint32_t bad;
    CHECK(tj_replay(&back, j.out.data, j.out.size, &truncated, &bad) == 0);
    CHECK(same_job(&j, &back));
    tj_free(&back);
    tj_free(&j);
}

/* A move's two steps (docs/TRANSFERS.md C1): done, then moved once the
 * source is gone - written, read back, and refused out of order. */
static void test_moved(void)
{
    struct tj_job j;
    CHECK(tj_init(&j, TJ_MOVE, TJ_ASK, 0, 9, "/dst", true) == 0);
    CHECK(tj_add_source(&j, "/src/a") == 0);
    uint32_t a;
    CHECK(tj_add_item(&j, TJ_NONE, 0, TJ_FILE, 3, 5, "a", &a) == 0);
    CHECK(tj_set_walked(&j) == 0);
    CHECK(tj_set_moved(&j, a) == -EINVAL);                  /* not done yet */
    CHECK(tj_set_done(&j, a, TJ_DONE_CREATED) == 0);
    CHECK(tj_set_moved(&j, a) == 0);
    CHECK(j.items[a].done == (TJ_DONE_CREATED | TJ_DONE_MOVED));
    CHECK(tj_set_moved(&j, a) == -EINVAL);                  /* twice */
    CHECK(tj_set_moved(&j, 7) == -EINVAL);
    CHECK(strstr(j.out.data, "\nmoved 0\n") != NULL);
    struct tj_job r;
    bool truncated;
    uint32_t bad;
    CHECK(tj_replay(&r, j.out.data, j.out.size, &truncated, &bad) == 0);
    CHECK(r.items[0].done == (TJ_DONE_CREATED | TJ_DONE_MOVED));
    tj_free(&r);
    /* "moved" for an item not done, or in a copy job: refused. */
    const char *bad_copy = "KTJ 1\njob 1 0 0 1 /d\nsrc /s/a\nitem 4294967295 0 1 1 1 a\n"
                           "walked\ndone 0 1\nmoved 0\n";
    CHECK(tj_replay(&r, bad_copy, strlen(bad_copy), &truncated, &bad) == -EINVAL && bad == 7);
    const char *bad_order = "KTJ 1\njob 2 0 0 1 /d\nsrc /s/a\nitem 4294967295 0 1 1 1 a\n"
                            "walked\nmoved 0\n";
    CHECK(tj_replay(&r, bad_order, strlen(bad_order), &truncated, &bad) == -EINVAL && bad == 6);
    struct tj_job c;
    CHECK(tj_init(&c, TJ_COPY, TJ_ASK, 0, 9, "/dst", false) == 0);
    CHECK(tj_add_source(&c, "/src/a") == 0);
    CHECK(tj_add_item(&c, TJ_NONE, 0, TJ_FILE, 3, 5, "a", &a) == 0);
    CHECK(tj_set_done(&c, a, TJ_DONE_CREATED) == 0);
    CHECK(tj_set_moved(&c, a) == -EINVAL);                  /* not a move */
    tj_free(&c);
    tj_free(&j);
}

/* TR5: `sum`, `old` and an undo job's `left`, written and read back,
 * the whole job rewritten, and every hostile form refused. */
static void test_sums_and_undo(void)
{
    struct tj_job j;
    build(&j, true);
    uint8_t s1[TJ_SUM_SIZE], s2[TJ_SUM_SIZE];
    for (int i = 0; i < TJ_SUM_SIZE; i++) {
        s1[i] = (uint8_t)(i * 7 + 1);
        s2[i] = (uint8_t)(255 - i);
    }
    CHECK(tj_set_done(&j, 1, TJ_DONE_REPLACED) == 0);
    CHECK(tj_set_sum(&j, 1, s1) == 0);
    CHECK(tj_set_sum(&j, 1, s2) == -EINVAL);                /* once         */
    CHECK(tj_set_sum(&j, 0, s2) == -EINVAL);                /* a folder     */
    CHECK(tj_set_sum(&j, 99, s2) == -EINVAL);
    CHECK(tj_set_sum(&j, 4, s2) == 0);                      /* (waiting: fine) */
    CHECK(tj_set_old(&j, 1, "x.txt") == 0);
    CHECK(tj_set_old(&j, 1, "x (2).txt") == -EINVAL);       /* once         */
    CHECK(tj_set_old(&j, 2, "a.jpg") == -EINVAL);           /* not replaced */
    CHECK(tj_set_old(&j, 1, "a/b") == -EINVAL || tj_old_name(&j, 1) != NULL);
    CHECK(tj_set_left(&j, 2, TJ_REASON_CHANGED, 0) == -EINVAL);     /* not an undo */
    CHECK(tj_sum(&j, 1) != NULL && memcmp(tj_sum(&j, 1), s1, TJ_SUM_SIZE) == 0);
    CHECK(tj_sum(&j, 2) == NULL);
    CHECK(tj_old_name(&j, 1) != NULL && strcmp(tj_old_name(&j, 1), "x.txt") == 0);
    struct tj_job back;
    bool truncated;
    uint32_t bad;
    CHECK(replay_copy(j.out.data, j.out.size, &back, &truncated, &bad) == 0);
    CHECK(!truncated && same_job(&j, &back));
    tj_free(&back);
    CHECK(tj_write_all(&j) == 0);
    CHECK(replay_copy(j.out.data, j.out.size, &back, &truncated, &bad) == 0);
    CHECK(!truncated && same_job(&j, &back));
    tj_free(&back);
    tj_free(&j);

    /* An undo job: what it leaves, and why. */
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, TJ_UNDO, 5, "/dst", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_MOVE, TJ_KEEP_BOTH, TJ_UNDO, 5, "/dst", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_DELETE, TJ_ASK, TJ_UNDO | TJ_TRASH, 5, "/dst", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_DELETE, TJ_ASK, TJ_UNDO, 5, "/dst", true) == 0);
    CHECK(tj_add_source(&j, "/dst/a") == 0);
    CHECK(tj_add_source(&j, "/dst/b") == 0);
    uint32_t a, b;
    CHECK(tj_add_item(&j, TJ_NONE, 0, TJ_FILE, 3, 5, "a", &a) == 0);
    CHECK(tj_add_item(&j, TJ_NONE, 1, TJ_FILE, 4, 6, "b", &b) == 0);
    CHECK(tj_set_sum(&j, a, s1) == 0);
    CHECK(tj_set_walked(&j) == 0);
    CHECK(tj_set_left(&j, a, TJ_REASON_CHANGED, 0) == 0);
    CHECK(j.items[a].state == TJ_DONE && j.items[a].done == TJ_DONE_SKIPPED &&
          j.items[a].reason == TJ_REASON_CHANGED);
    CHECK(tj_set_left(&j, a, TJ_REASON_GONE, 0) == -EINVAL);        /* done   */
    CHECK(tj_set_left(&j, b, TJ_REASON_NONE, 0) == -EINVAL);
    CHECK(tj_set_left(&j, b, 12, 0) == -EINVAL);
    CHECK(tj_set_left(&j, b, TJ_REASON_ERROR, -1) == -EINVAL);
    CHECK(tj_set_left(&j, b, TJ_REASON_ERROR, EACCES) == 0);
    CHECK(j.done == 2 && j.waiting == 0);
    CHECK(tj_set_keep(&j, a) == -EINVAL);                   /* a delete's   */
    CHECK(tj_set_old(&j, b, "b") == 0);                     /* (an undo's: given) */
    CHECK(tj_set_undoes(&j, 0) == -EINVAL && tj_set_undoes(&j, 5) == -EINVAL);
    CHECK(tj_set_undoes(&j, 4) == 0 && tj_set_undoes(&j, 3) == -EINVAL);
    CHECK(tj_set_undone(&j, 9) == -EINVAL);                 /* not ended    */
    CHECK(replay_copy(j.out.data, j.out.size, &back, &truncated, &bad) == 0);
    CHECK(!truncated && same_job(&j, &back));
    tj_free(&back);
    CHECK(tj_write_all(&j) == 0);
    CHECK(strstr(j.out.data, "\nleft 0 10 0\n") != NULL &&
          strstr(j.out.data, "\nleft 1 2 13\n") != NULL);
    CHECK(replay_copy(j.out.data, j.out.size, &back, &truncated, &bad) == 0);
    CHECK(!truncated && same_job(&j, &back) && back.undoes == 4);
    tj_free(&back);
    tj_free(&j);

    /* An undo's move back: a Restore that asks, folders kept; an ended
     * job's undone mark comes after its end. */
    CHECK(tj_init(&j, TJ_MOVE, TJ_ASK, TJ_RESTORE, 5, "/dst", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_MOVE, TJ_ASK, TJ_UNDO | TJ_RESTORE, 5, "/dst", false) == 0);
    tj_free(&j);
    CHECK(tj_init(&j, TJ_MOVE, TJ_ASK, TJ_UNDO, 6, "/src", true) == 0);
    CHECK(tj_add_source(&j, "/dst/photos") == 0);
    uint32_t d, f;
    CHECK(tj_add_item(&j, TJ_NONE, 0, TJ_DIR, 0, 5, "photos", &d) == 0);
    CHECK(tj_add_item(&j, d, 0, TJ_FILE, 4, 6, "a.jpg", &f) == 0);
    CHECK(tj_set_keep(&j, f) == -EINVAL && tj_set_keep(&j, 9) == -EINVAL);
    CHECK(tj_set_keep(&j, d) == 0 && tj_set_keep(&j, d) == -EINVAL);
    CHECK(tj_set_old(&j, d, "photos") == -EINVAL && tj_set_old(&j, f, "a (2).jpg") == 0);
    CHECK(tj_set_walked(&j) == 0);
    CHECK(tj_set_undoes(&j, 2) == 0);
    CHECK(tj_set_done(&j, d, TJ_DONE_MERGED) == 0);
    CHECK(tj_set_done(&j, f, TJ_DONE_MOVED) == 0);
    CHECK(tj_set_end(&j, TJ_END_FINISHED) == 0);
    CHECK(tj_set_undoes(&j, 3) == -EINVAL);
    CHECK(tj_set_undone(&j, 0) == -EINVAL && tj_set_undone(&j, 6) == -EINVAL);
    CHECK(tj_set_undone(&j, 8) == 0 && tj_set_undone(&j, 9) == -EINVAL);
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1)
            CHECK(tj_write_all(&j) == 0);
        CHECK(replay_copy(j.out.data, j.out.size, &back, &truncated, &bad) == 0);
        CHECK(!truncated && same_job(&j, &back) && back.items[d].keep &&
              back.undone_by == 8 && back.undoes == 2 &&
              strcmp(tj_old_name(&back, f), "a (2).jpg") == 0);
        tj_free(&back);
    }
    tj_free(&j);

    /* Hostile records. */
    const char *head = "KTJ 1\njob 1 0 0 7 /d\nsrc /s/a\nitem 4294967295 0 1 5 0 a\n";
    char hex[2 * TJ_SUM_SIZE + 2], buf[1024];
    memset(hex, 'a', 2 * TJ_SUM_SIZE);
    hex[2 * TJ_SUM_SIZE] = '\0';
    snprintf(buf, sizeof buf, "%ssum 0 %s\n", head, hex);
    {
        struct tj_job r;
        CHECK(replay_copy(buf, strlen(buf), &r, &truncated, &bad) == 0);
        tj_free(&r);
    }
    snprintf(buf, sizeof buf, "%ssum 0 %s\nsum 0 %s\n", head, hex, hex);
    refuse(buf, 6);                                         /* twice        */
    snprintf(buf, sizeof buf, "%ssum 0 %.127s\n", head, hex);
    refuse(buf, 5);                                         /* short        */
    snprintf(buf, sizeof buf, "%ssum 0 %sa\n", head, hex);
    refuse(buf, 5);                                         /* long         */
    hex[5] = 'g';
    snprintf(buf, sizeof buf, "%ssum 0 %s\n", head, hex);
    refuse(buf, 5);                                         /* not hex      */
    hex[5] = 'a';
    snprintf(buf, sizeof buf, "%ssum 1 %s\n", head, hex);
    refuse(buf, 5);                                         /* no item 1    */
    snprintf(buf, sizeof buf, "KTJ 1\njob 1 0 0 7 /d\nsrc /s/a\nitem 4294967295 0 2 0 0 a\n"
             "sum 0 %s\n", hex);
    refuse(buf, 5);                                         /* a folder     */
    snprintf(buf, sizeof buf, "%sold 0 x\n", head);
    refuse(buf, 5);                                         /* not done     */
    snprintf(buf, sizeof buf, "%sdone 0 1\nold 0 x\n", head);
    refuse(buf, 6);                                         /* not replaced */
    snprintf(buf, sizeof buf, "%sdone 0 2\nold 0 %%2E%%2E\n", head);
    refuse(buf, 6);                                         /* ".."         */
    snprintf(buf, sizeof buf, "%sleft 0 10 0\n", head);
    refuse(buf, 5);                                         /* not an undo  */
    const char *uhead = "KTJ 1\njob 3 0 8 7 /d\nsrc /s/a\nitem 4294967295 0 1 5 0 a\n";
    snprintf(buf, sizeof buf, "%sleft 0 0 0\n", uhead);
    refuse(buf, 5);                                         /* no reason    */
    snprintf(buf, sizeof buf, "%sleft 0 12 0\n", uhead);
    refuse(buf, 5);
    snprintf(buf, sizeof buf, "%sleft 0 2 4096\n", uhead);
    refuse(buf, 5);                                         /* errno range  */
    snprintf(buf, sizeof buf, "%sleft 0 5\n", uhead);
    refuse(buf, 5);                                         /* a word short */
    refuse("KTJ 1\njob 1 0 8 7 /d\n", 2);                 /* an undo copy */
    refuse("KTJ 1\njob 2 1 8 7 /d\n", 2);                 /* undo keep-both */
    refuse("KTJ 1\njob 2 0 2 7 /d\n", 2);                 /* Restore asks: an undo's only */
    {
        const char *mhead = "KTJ 1\njob 2 0 8 7 /d\nsrc /s/a\nitem 4294967295 0 2 0 0 a\n"
                            "item 0 0 1 5 0 f\n";
        snprintf(buf, sizeof buf, "%skeep 1\n", mhead);
        refuse(buf, 6);                                     /* keep a file  */
        snprintf(buf, sizeof buf, "%skeep 0\nkeep 0\n", mhead);
        refuse(buf, 7);                                     /* twice        */
        snprintf(buf, sizeof buf, "%skeep 0\n", uhead);
        refuse(buf, 5);                                     /* a delete's   */
        snprintf(buf, sizeof buf, "%sold 0 x\n", mhead);
        refuse(buf, 6);                                     /* a folder's   */
        snprintf(buf, sizeof buf, "%sundoes 0\n", mhead);
        refuse(buf, 6);
        snprintf(buf, sizeof buf, "%sundoes 7\n", mhead);
        refuse(buf, 6);                                     /* itself       */
        snprintf(buf, sizeof buf, "%sundoes 3\nundoes 4\n", mhead);
        refuse(buf, 7);
        snprintf(buf, sizeof buf, "%sundoes 3\n", head);
        refuse(buf, 5);                                     /* not an undo  */
        snprintf(buf, sizeof buf, "%sundone 9\n", head);
        refuse(buf, 5);                                     /* not ended    */
        snprintf(buf, sizeof buf, "%send 1\nundone 9\nundone 10\n", head);
        refuse(buf, 7);
        snprintf(buf, sizeof buf, "%send 1\nundone 7\n", head);
        refuse(buf, 6);                                     /* itself       */
    }
}

/* TR5: b2sum lines (sumlist.c), plain and escaped as GNU b2sum does. */
static void test_sum_lines(void)
{
    uint8_t sum[TJ_SUM_SIZE];
    for (int i = 0; i < TJ_SUM_SIZE; i++)
        sum[i] = (uint8_t)(i * 17);
    char hex[2 * TJ_SUM_SIZE + 1];
    for (int i = 0; i < TJ_SUM_SIZE; i++)
        snprintf(hex + 2 * i, 3, "%02x", sum[i]);
    char line[TL_LINE_MAX], want[TL_LINE_MAX];
    snprintf(want, sizeof want, "%s  photos/a b.jpg\n", hex);
    CHECK(tl_line(sum, "photos/a b.jpg", line, sizeof line) == (int)strlen(want) &&
          strcmp(line, want) == 0);
    snprintf(want, sizeof want, "\\%s  a\\\\b\\nc\\rd\n", hex);
    CHECK(tl_line(sum, "a\\b\nc\rd", line, sizeof line) == (int)strlen(want) &&
          strcmp(line, want) == 0);
    /* Limits: empty, too small (by one), the longest escaped path fits. */
    CHECK(tl_line(sum, "", line, sizeof line) == -EINVAL);
    size_t need = strlen("x") + 2 * TJ_SUM_SIZE + 3;
    CHECK(tl_line(sum, "x", line, need) == -ENAMETOOLONG);
    CHECK(tl_line(sum, "x", line, need + 1) == (int)need);
    char worst[TJ_PATH_MAX];
    memset(worst, '\n', sizeof worst - 1);
    worst[sizeof worst - 1] = '\0';
    CHECK(tl_line(sum, worst, line, sizeof line) > 0);
}

/* The parser of a list (TJ_CHECK): every line tl_line writes reads back
 * as it was; b2sum's other forms; hostile lines refused. */
static void test_sum_parse(void)
{
    uint8_t sum[TJ_SUM_SIZE], got[TJ_SUM_SIZE];
    for (int i = 0; i < TJ_SUM_SIZE; i++)
        sum[i] = (uint8_t)(i * 29 + 7);
    char hex[2 * TJ_SUM_SIZE + 1], HEX[2 * TJ_SUM_SIZE + 1];
    for (int i = 0; i < TJ_SUM_SIZE; i++) {
        snprintf(hex + 2 * i, 3, "%02x", sum[i]);
        snprintf(HEX + 2 * i, 3, "%02X", sum[i]);
    }
    char line[TL_READ_MAX + 8], path[TJ_PATH_MAX];
    static const char *const names[] = { "a.txt", "photos/a b.jpg", "a\\b", "new\nline",
                                         "cr\r", "x) = y", " lead", "*star" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        int n = tl_line(sum, names[i], line, sizeof line);
        memset(got, 0, sizeof got);
        CHECK(n > 0 && tl_parse(line, (size_t)n - 1, got, path) == 1 &&
              memcmp(got, sum, sizeof sum) == 0 && strcmp(path, names[i]) == 0);
    }
#define PARSES(text, want) do {                                               \
        snprintf(line, sizeof line, "%s", text);                              \
        CHECK(tl_parse(line, strlen(line), got, path) == 1 &&                 \
              memcmp(got, sum, sizeof sum) == 0 && strcmp(path, want) == 0);  \
    } while (0)
#define REFUSED(text, err) do {                                               \
        snprintf(line, sizeof line, "%s", text);                              \
        CHECK(tl_parse(line, strlen(line), got, path) == (err));              \
    } while (0)
    char text[TL_READ_MAX + 8];
    snprintf(text, sizeof text, "%s *bin.dat", hex);
    PARSES(text, "bin.dat");
    snprintf(text, sizeof text, "%s  upper.txt", HEX);
    PARSES(text, "upper.txt");
    snprintf(text, sizeof text, "%s  dos.txt\r", hex);
    PARSES(text, "dos.txt");
    snprintf(text, sizeof text, "%s  ./././a/b", hex);
    PARSES(text, "a/b");
    snprintf(text, sizeof text, "BLAKE2b (tag form.txt) = %s", hex);
    PARSES(text, "tag form.txt");
    snprintf(text, sizeof text, "BLAKE2b-512 (dir/x) = y) = %s", hex);
    PARSES(text, "dir/x) = y");
    snprintf(text, sizeof text, "\\BLAKE2b (a\\nb) = %s", hex);
    PARSES(text, "a\nb");
    CHECK(tl_parse("", 0, got, path) == 0);
    CHECK(tl_parse("\r", 1, got, path) == 0);
    /* Hostile: paths out of the folder, odd sums, bad escapes. */
    static const char *const bad_paths[] = { "/etc/passwd", "../up", "a/../../b", "a//b",
                                             "a/", ".", "./", "a/./b", "..", "" };
    for (size_t i = 0; i < sizeof bad_paths / sizeof bad_paths[0]; i++) {
        snprintf(text, sizeof text, "%s  %s", hex, bad_paths[i]);
        REFUSED(text, -EINVAL);
        snprintf(text, sizeof text, "BLAKE2b (%s) = %s", bad_paths[i], hex);
        REFUSED(text, -EINVAL);
    }
    snprintf(text, sizeof text, "%.64s  short.txt", hex);           /* BLAKE2b-256 */
    REFUSED(text, -EINVAL);
    snprintf(text, sizeof text, "BLAKE2b-256 (a) = %.64s", hex);
    REFUSED(text, -EINVAL);
    snprintf(text, sizeof text, "%s a.txt", hex);                   /* one space   */
    REFUSED(text, -EINVAL);
    snprintf(text, sizeof text, "%s", hex);                         /* no path     */
    REFUSED(text, -EINVAL);
    snprintf(text, sizeof text, "%sg  a", hex + 1);                 /* not hex     */
    REFUSED(text, -EINVAL);
    snprintf(text, sizeof text, "\\%s  a\\tb", hex);                /* bad escape  */
    REFUSED(text, -EINVAL);
    snprintf(text, sizeof text, "\\%s  ends\\", hex);
    REFUSED(text, -EINVAL);
    snprintf(text, sizeof text, "%s  in\rside", hex);               /* bare CR     */
    REFUSED(text, -EINVAL);
    snprintf(text, sizeof text, "BLAKE2b (a) - %s", hex);
    REFUSED(text, -EINVAL);
    REFUSED("# a comment", -EINVAL);
    /* A NUL inside the path. */
    snprintf(text, sizeof text, "%s  a?b", hex);
    text[2 * TJ_SUM_SIZE + 3] = '\0';
    CHECK(tl_parse(text, 2 * TJ_SUM_SIZE + 5, got, path) == -EINVAL);
    /* Lengths: the longest path fits, one more doesn't; a line past
     * TL_READ_MAX is refused before it is read. */
    char longest[TJ_PATH_MAX];
    for (size_t i = 0; i < TJ_PATH_MAX - 2; i++)
        longest[i] = i % 100 == 99 ? '/' : 'a';
    longest[TJ_PATH_MAX - 2] = '\0';
    snprintf(text, sizeof text, "%s  %s", hex, longest);
    PARSES(text, longest);
    snprintf(text, sizeof text, "%s  %sb", hex, longest);
    REFUSED(text, -ENAMETOOLONG);
    char huge[TL_READ_MAX + 2];
    memset(huge, 'a', sizeof huge);
    CHECK(tl_parse(huge, sizeof huge, got, path) == -ENAMETOOLONG);
#undef PARSES
#undef REFUSED
}

/* K1455: a failed job's end, with its error, is recorded, written whole
 * and read back; a bad error or a second end is refused. */
static void test_failed_end(void)
{
    struct tj_job j, back;
    bool truncated;
    uint32_t bad;
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 9, "/dst", true) == 0);
    CHECK(tj_add_source(&j, "/src/a") == 0);
    CHECK(tj_set_failed(&j, 0) == -EINVAL && tj_set_failed(&j, 5000) == -EINVAL);
    CHECK(tj_set_failed(&j, EIO) == 0 && j.ended == TJ_END_FAILED && j.end_error == EIO);
    CHECK(tj_set_failed(&j, EIO) == -EINVAL && tj_set_end(&j, TJ_END_FINISHED) == -EINVAL);
    CHECK(memmem(j.out.data, j.out.size, "end 3 5\n", 8) != NULL);
    CHECK(replay_copy(j.out.data, j.out.size, &back, &truncated, &bad) == 0);
    CHECK(back.ended == TJ_END_FAILED && back.end_error == EIO);
    tj_free(&back);
    CHECK(tj_write_all(&j) == 0 && memmem(j.out.data, j.out.size, "end 3 5\n", 8) != NULL);
    tj_free(&j);
    /* `end 3` needs its error; `end 1 5` takes none. */
    static const char *const wrong[] = { "end 3\n", "end 1 5\n", "end 3 0\n", "end 4 5\n" };
    for (size_t i = 0; i < sizeof wrong / sizeof wrong[0]; i++) {
        CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 9, "/dst", true) == 0);
        CHECK(tj_add_source(&j, "/src/a") == 0);
        size_t n = j.out.size, add = strlen(wrong[i]);
        char *buf = malloc(n + add);
        memcpy(buf, j.out.data, n);
        memcpy(buf + n, wrong[i], add);
        int r = replay_copy(buf, n + add, &back, &truncated, &bad);
        CHECK(r != 0 || back.ended == 0);
        if (r == 0)
            tj_free(&back);
        free(buf);
        tj_free(&j);
    }
}

int main(void)
{
    test_sum_lines();
    test_sum_parse();
    test_paths();
    test_rules();
    test_round_trip();
    test_hostile();
    test_policy();
    test_big();
    test_moved();
    test_sums_and_undo();
    test_failed_end();
    if (failures != 0) {
        printf("transfer engine (journal, rules): %d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("transfer engine (journal, rules): %d checks passed\n", checks);
    return 0;
}
