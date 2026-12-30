/*
 * transfer_jobs_test.c - host check of the panel's list of transferk's
 * jobs (user/programs/desktop/transfer_jobs.c), with the sanitizers.
 *
 * The cases are the TR3 review's finding 2: with transferk's 64 jobs
 * heard of (most since dropped by transferk without a word), a new job
 * must still be listed; and a watch's answer that says some messages
 * were lost must not make the list forget a job.
 */
#include <stdio.h>
#include <string.h>

#include "transfer_jobs.h"

static int checks, failures;

#define CHECK(c) do {                                                           \
    checks++;                                                                   \
    if (!(c)) {                                                                 \
        failures++;                                                             \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                     \
    }                                                                           \
} while (0)

static bool has(const struct tjobs *t, uint64_t job, uint8_t state)
{
    for (uint32_t i = 0; i < t->count; i++)
        if (t->jobs[i].job == job)
            return t->jobs[i].state == state;
    return false;
}

static void test_basics(void)
{
    struct tjobs t;
    memset(&t, 0, sizeof t);
    tjobs_seed_begin(&t);
    tjobs_told(&t, 1, TX_RUNNING);
    tjobs_told(&t, 2, TX_WAITING);
    tjobs_told(&t, 3, TX_FINISHED);
    CHECK(t.count == 3 && tjobs_active(&t) == 2 && tjobs_waiting(&t));
    tjobs_told(&t, 2, TX_RUNNING);                  /* told again: same place */
    CHECK(t.count == 3 && !tjobs_waiting(&t) && has(&t, 2, TX_RUNNING));
    for (uint8_t s = 0; s <= TX_ASKING + 1; s++)
        CHECK(tjobs_active_state(s) ==
              (s == TX_QUEUED || s == TX_RUNNING || s == TX_PAUSED || s == TX_WAITING ||
               s == TX_ASKING));
    /* An agent's job waiting for the person's yes (TR6) wants them too. */
    tjobs_told(&t, 4, TX_ASKING);
    CHECK(tjobs_waiting(&t) && tjobs_active(&t) == 3);
}

static void test_seed(void)
{
    struct tjobs t;
    memset(&t, 0, sizeof t);
    tjobs_seed_begin(&t);
    tjobs_told(&t, 1, TX_RUNNING);
    tjobs_told(&t, 2, TX_RUNNING);
    tjobs_told(&t, 3, TX_FINISHED);
    /* A new watch: 1 told again; 2's message lost (2 of 3 sent): nothing
     * is forgotten. */
    tjobs_seed_begin(&t);
    tjobs_told(&t, 1, TX_RUNNING);
    CHECK(!tjobs_seed_end(&t, 1, 2) && t.count == 3);
    /* Every one sent: those not told (2 gone, 3 ended) are forgotten. */
    tjobs_seed_begin(&t);
    tjobs_told(&t, 1, TX_PAUSED);
    CHECK(tjobs_seed_end(&t, 1, 1) && t.count == 1 && has(&t, 1, TX_PAUSED));
    CHECK(!tjobs_seed_end(&t, 1, 1));               /* nothing more to drop */
    /* Nothing left at all. */
    tjobs_seed_begin(&t);
    CHECK(tjobs_seed_end(&t, 0, 0) && t.count == 0 && tjobs_active(&t) == 0);
}

static void test_full(void)
{
    /* 64 jobs heard of, all ended: transferk has dropped one for a new
     * job, which must be listed (it was thrown away before the fix, and
     * with nothing active the panel never asked again). */
    struct tjobs t;
    memset(&t, 0, sizeof t);
    tjobs_seed_begin(&t);
    for (uint64_t j = 1; j <= TX_JOBS_MAX; j++)
        tjobs_told(&t, j, TX_FINISHED);
    CHECK(t.count == TX_JOBS_MAX && tjobs_active(&t) == 0);
    tjobs_told(&t, 1000, TX_RUNNING);
    CHECK(t.count == TX_JOBS_MAX && has(&t, 1000, TX_RUNNING) && tjobs_active(&t) == 1);

    /* All 64 active (some long gone from transferk): the one heard of
     * longest ago makes room, never the new one. */
    memset(&t, 0, sizeof t);
    for (uint64_t j = 1; j <= TX_JOBS_MAX; j++) {
        tjobs_seed_begin(&t);                       /* each in a later watch */
        tjobs_told(&t, j, TX_QUEUED);
    }
    tjobs_seed_begin(&t);
    tjobs_told(&t, 2000, TX_RUNNING);
    CHECK(t.count == TX_JOBS_MAX && has(&t, 2000, TX_RUNNING));
    bool first_gone = true;
    for (uint32_t i = 0; i < t.count; i++)
        first_gone &= t.jobs[i].job != 1;
    CHECK(first_gone && has(&t, 2, TX_QUEUED));
    /* Many new jobs in a row on a full list: each is kept as it comes. */
    for (uint64_t j = 3000; j < 3000 + 3 * TX_JOBS_MAX; j++) {
        tjobs_told(&t, j, TX_RUNNING);
        CHECK(has(&t, j, TX_RUNNING) && t.count == TX_JOBS_MAX);
    }
}

/* "When all jobs are done: notify" (K821): once, when the last active
 * job ends; not while one is paused or waits for the person; a job
 * heard of only as ended counts; one lost from transferk's list without
 * its last word counts as ended; text for each mix. */
static void test_all_done(void)
{
    struct tjobs t;
    struct tjobs_done d;
    char text[128];
    memset(&t, 0, sizeof t);
    CHECK(!tjobs_all_done(&t, &d));                 /* nothing ever ran */
    tjobs_seed_begin(&t);
    tjobs_told(&t, 1, TX_RUNNING);
    tjobs_told(&t, 2, TX_QUEUED);
    CHECK(!tjobs_all_done(&t, &d));
    tjobs_told(&t, 1, TX_FINISHED);
    CHECK(!tjobs_all_done(&t, &d));                 /* job 2 still to run */
    tjobs_told(&t, 2, TX_RUNNING);
    tjobs_told(&t, 2, TX_WAITING);                  /* waits for the person */
    CHECK(!tjobs_all_done(&t, &d));
    tjobs_told(&t, 2, TX_PAUSED);
    CHECK(!tjobs_all_done(&t, &d));
    tjobs_told(&t, 2, TX_FAILED);
    CHECK(tjobs_all_done(&t, &d) && d.finished == 1 && d.failed == 1 && d.cancelled == 0 &&
          d.unknown == 0);
    tjobs_done_text(&d, text, sizeof text);
    CHECK(strcmp(text, "1 finished, 1 failed. Open Transfers to see why.") == 0);
    CHECK(!tjobs_all_done(&t, &d));                 /* once */
    tjobs_told(&t, 2, TX_FAILED);                   /* told again (a reseed) */
    CHECK(!tjobs_all_done(&t, &d));
    /* A job heard of only as ended (it ran between two looks). */
    tjobs_told(&t, 7, TX_FINISHED);
    CHECK(tjobs_all_done(&t, &d) && d.finished == 1 && d.failed == 0);
    tjobs_done_text(&d, text, sizeof text);
    CHECK(strcmp(text, "Your transfer has finished.") == 0);
    /* Its end lost (a full port): the next complete watch drops it. */
    tjobs_told(&t, 8, TX_RUNNING);
    tjobs_told(&t, 9, TX_RUNNING);
    CHECK(!tjobs_all_done(&t, &d));
    tjobs_told(&t, 9, TX_CANCELLED);
    tjobs_seed_begin(&t);
    CHECK(tjobs_seed_end(&t, 0, 0));
    CHECK(tjobs_all_done(&t, &d) && d.cancelled == 1 && d.unknown == 1 && d.finished == 0);
    tjobs_done_text(&d, text, sizeof text);
    CHECK(strcmp(text, "1 cancelled, 1 ended.") == 0);
    /* Three finished; then a cleared list (transferk ended) says nothing. */
    for (uint64_t j = 20; j < 23; j++) {
        tjobs_told(&t, j, TX_RUNNING);
        tjobs_told(&t, j, TX_FINISHED);
    }
    CHECK(tjobs_all_done(&t, &d) && d.finished == 3);
    tjobs_done_text(&d, text, sizeof text);
    CHECK(strcmp(text, "3 transfers finished.") == 0);
    tjobs_told(&t, 30, TX_RUNNING);
    CHECK(!tjobs_all_done(&t, &d));
    tjobs_clear(&t);
    CHECK(!tjobs_all_done(&t, &d) && t.count == 0);
    /* A short buffer is cut, never overrun. */
    struct tjobs_done mix = { 12, 34, 56, 78 };
    char tiny[10];
    tjobs_done_text(&mix, tiny, sizeof tiny);
    CHECK(strlen(tiny) == sizeof tiny - 1);
}

int main(void)
{
    test_basics();
    test_seed();
    test_full();
    test_all_done();
    printf("panel transfer jobs: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
