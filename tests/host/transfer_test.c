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
            x->error != y->error || x->tried != y->tried || x->seen_size != y->seen_size ||
            x->seen_mtime != y->seen_mtime || strcmp(tj_name(a, i), tj_name(b, i)) != 0 ||
            strcmp(tj_dest_name(a, i), tj_dest_name(b, i)) != 0)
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
    CHECK(tj_set_aside(&j, 2, TJ_REASON_CONFLICT, 0, 5, 99) == 0);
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
    refuse("KTJ 1\njob 4 0 0 7 /d\n", 2);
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
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a\naside 0 10 0 0 0\n", head);   /* TJ_REASON_MAX + 1 */
    refuse(buf, 5);
    snprintf(buf, sizeof buf, "%sitem 4294967295 0 1 5 0 a\ndecide 0 1\n", head);
    refuse(buf, 5);                                         /* not aside    */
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

int main(void)
{
    test_paths();
    test_rules();
    test_round_trip();
    test_hostile();
    test_policy();
    test_big();
    test_moved();
    if (failures != 0) {
        printf("transfer engine (journal, rules): %d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("transfer engine (journal, rules): %d checks passed\n", checks);
    return 0;
}
