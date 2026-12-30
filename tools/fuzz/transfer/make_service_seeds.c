/*
 * make_service_seeds.c - seeds for fuzz-transfer-service (fuzz_service.c):
 * whole conversations with transferk in the fuzzer's input format - a
 * hello, a copy with a conflict decided, pause/resume/cancel, a delete,
 * a watch, an agent and another account - some of them after journals
 * planted at start (real ones made with the journal API, and one cut
 * short), so the fuzzer starts from the service's deep paths, not its
 * refusals. Nothing binary is kept in git: the build makes these.
 *
 *   make_service_seeds DIR
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "transfer/protocol.h"
#include "transfer/journal.h"

#define ME 1000u                        /* the fuzzer's person (as its test) */

static uint8_t buf[8192];
static size_t used;
static unsigned seeds;

static void put(const void *p, size_t n)
{
    if (used + n > sizeof buf) {
        fprintf(stderr, "make_service_seeds: seed too big\n");
        exit(1);
    }
    memcpy(buf + used, p, n);
    used += n;
}

static void byte(uint8_t b) { put(&b, 1); }

/* One message: who (bit 2: tick after), attach kind, the bytes. */
static void msg(uint8_t who, uint8_t attach, const void *m, size_t n)
{
    byte(who);
    byte(attach);
    byte((uint8_t)n);
    put(m, n);
}

static void hello(uint8_t who)
{
    struct tx_header h = { .type = TX_HELLO, .version = TX_VERSION, .request = 1 };
    msg(who, 1, &h, sizeof h);
}

static void simple(uint8_t who, uint16_t type)
{
    struct tx_header h = { .type = type, .version = TX_VERSION, .request = 2 };
    msg(who, 0, &h, sizeof h);
}

static void ref(uint8_t who, uint16_t type, uint64_t job)
{
    struct tx_job_ref r = { .header = { .type = type, .version = TX_VERSION, .request = 3 },
                            .job = job };
    msg(who, 0, &r, sizeof r);
}

static void decide(uint8_t who, uint16_t type, uint64_t job, uint8_t reason, uint8_t d)
{
    struct tx_decide m = { .header = { .type = type, .version = TX_VERSION, .request = 4 },
                           .job = job, .reason = reason, .decision = d };
    msg(who, 0, &m, sizeof m);
}

static void files(uint8_t who, uint64_t job, uint32_t from, uint8_t filter)
{
    struct tx_files m = { .header = { .type = TX_FILES, .version = TX_VERSION }, .job = job,
                          .from = from, .filter = filter };
    msg(who, 0, &m, sizeof m);
}

static void file_act(uint8_t who, uint64_t job, uint32_t item, uint8_t action)
{
    struct tx_file_act m = { .header = { .type = TX_FILE_ACT, .version = TX_VERSION },
                             .job = job, .item = item, .action = action };
    msg(who, 0, &m, sizeof m);
}

static void watch(uint8_t who)
{
    struct tx_watch w = { .header = { .type = TX_WATCH, .version = TX_VERSION, .request = 5 },
                          .on = 1 };
    msg(who, 0, &w, sizeof w);
}

/* TX_JOB_NEW with its paths in shared memory ([n] then n*4 bytes). */
static void job_new_named(uint8_t who, uint8_t op, uint8_t conflict, uint32_t flags,
                          const char *dest, const char *src, const char *name);

static void job_new(uint8_t who, uint8_t op, uint8_t conflict, uint32_t flags,
                    const char *dest, const char *src)
{
    job_new_named(who, op, conflict, flags, dest, src, NULL);
}

/* The same, with the source's name at the destination (a Restore, an
 * Undo's move; TR4). */
static void job_new_named(uint8_t who, uint8_t op, uint8_t conflict, uint32_t flags,
                          const char *dest, const char *src, const char *name)
{
    struct tx_job_new m = { .header = { .type = TX_JOB_NEW, .version = TX_VERSION,
                                        .request = 6 },
                            .op = op, .conflict = conflict, .named = name != NULL,
                            .flags = flags };
    msg(who, 2, &m, sizeof m);
    uint8_t paths[1020] = { 0 };
    struct tx_paths head = { .count = 1 };
    size_t at = sizeof head;
    at += (size_t)snprintf((char *)paths + at, sizeof paths - at, "%s", dest) + 1;
    at += (size_t)snprintf((char *)paths + at, sizeof paths - at, "%s", src) + 1;
    if (name != NULL)
        at += (size_t)snprintf((char *)paths + at, sizeof paths - at, "%s", name) + 1;
    head.bytes = (uint32_t)(at - sizeof head);
    memcpy(paths, &head, sizeof head);
    size_t words = (at + 3) / 4;
    byte((uint8_t)words);
    put(paths, words * 4);
}

static void ticks(int n)
{
    for (int i = 0; i < n; i++)
        simple(4, TX_LIST);             /* the person's LIST, ticking after */
}

/* The preamble: 'J', the count, then [id][length lo][length hi][bytes]. */
static void journal(uint8_t id, const struct tj_job *j, size_t cut)
{
    size_t n = cut != 0 && cut < j->out.size ? cut : j->out.size;
    byte(id);
    byte((uint8_t)(n & 0xFF));
    byte((uint8_t)(n >> 8));
    put(j->out.data, n);
}

static void make_job(struct tj_job *j, enum tj_op op, uint64_t id, const char *dest,
                     const char *src, uint32_t agent)
{
    if (tj_init(j, op, TJ_ASK, 0, id, dest, true) != 0 || tj_set_who(j, ME, agent) != 0 ||
        tj_add_source(j, src) != 0) {
        fprintf(stderr, "make_service_seeds: can't make a journal\n");
        exit(1);
    }
}

static void save(const char *dir)
{
    char path[512];
    snprintf(path, sizeof path, "%s/seed-%02u", dir, seeds++);
    FILE *f = fopen(path, "wb");
    if (f == NULL || fwrite(buf, 1, used, f) != used || fclose(f) != 0) {
        fprintf(stderr, "make_service_seeds: can't write %s\n", path);
        exit(1);
    }
    used = 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: make_service_seeds DIR\n");
        return 2;
    }
    const char *dir = argv[1];

    /* A copy into a folder with a conflict, decided, then forgotten. */
    hello(0);
    watch(0);
    job_new(0, TJ_COPY, TJ_ASK, TJ_VERIFY, "/a/dst", "/a/src");
    ticks(6);
    ref(0, TX_ITEMS, 1);
    decide(0, TX_DECIDE_ALL, 1, TJ_REASON_CONFLICT, TJ_DECIDE_KEEP_BOTH);
    ticks(6);
    ref(0, TX_PATHS, 1);
    ref(0, TX_FORGET, 1);
    save(dir);

    /* Two jobs on two disks; pause, resume, cancel; one decided singly. */
    hello(0);
    hello(1);
    job_new(0, TJ_MOVE, TJ_ASK, 0, "/b/dst", "/b/src");
    job_new(1, TJ_COPY, TJ_ASK, 0, "/a/dst", "/a/src");
    ref(0, TX_PAUSE, 2);
    ticks(3);
    ref(1, TX_RESUME, 2);
    ticks(3);
    decide(1, TX_DECIDE, 2, 0, TJ_DECIDE_SKIP);
    ref(0, TX_CANCEL, 1);
    ticks(6);
    simple(1, TX_GOODBYE);
    save(dir);

    /* Strangers and an agent among the person's own requests. */
    hello(2);
    hello(3);
    hello(0);
    simple(3, TX_LIST);
    job_new(3, TJ_DELETE, TJ_ASK, 0, "", "/a/src");
    job_new(2, TJ_COPY, TJ_ASK, 0, "/a/dst", "/a/src");
    job_new(0, TJ_DELETE, TJ_ASK, 0, "", "/b/src");
    ref(3, TX_CANCEL, 1);
    ticks(4);
    save(dir);

    /* Journals at start: a job to resume, a paused-looking delete, an
     * agent's planted order, one cut short. */
    struct tj_job a, b, c, d;
    make_job(&a, TJ_COPY, 3, "/b/dst", "/a/src", 0);
    make_job(&b, TJ_DELETE, 4, "/", "/b/src", 0);
    make_job(&c, TJ_DELETE, 5, "/", "/a/src", 7);
    make_job(&d, TJ_MOVE, 6, "/a/dst", "/b/src", 0);
    byte('J');
    byte(4);
    journal(3, &a, 0);
    journal(4, &b, 0);
    journal(5, &c, 0);
    journal(6, &d, 30);
    hello(0);
    watch(0);
    ticks(4);
    ref(0, TX_RESUME, 4);
    ticks(4);
    ref(0, TX_ITEMS, 3);
    job_new(0, TJ_COPY, TJ_KEEP_BOTH, 0, "/a/dst", "/b/src");
    ticks(4);
    save(dir);
    tj_free(&a);
    tj_free(&b);
    tj_free(&c);
    tj_free(&d);

    /* The Trash (TR4): Move to Trash, its top items, Restore under
     * another name into a folder that isn't there, Empty Trash; a
     * "restore" from outside the Trash. */
    hello(0);
    watch(0);
    job_new(0, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, "", "/b/src/x.txt");
    ticks(6);
    files(0, 1, 0, TX_FILTER_TOPS);
    job_new_named(0, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/b/gone/again", "/dst/files/old.txt",
                  "new.txt");
    ticks(6);
    files(0, 2, 0, TX_FILTER_TOPS);
    job_new(0, TJ_DELETE, TJ_ASK, TJ_TRASH, "", "/dst/files/x.txt");
    job_new_named(0, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/a/dst", "/a/src", "");
    job_new_named(0, TJ_MOVE, TJ_ASK, 0, "/b/dst", "/b/src/y.txt", "before.txt");
    ticks(6);
    save(dir);

    /* The per-file buttons (TR3): list, skip, last, stop, undo, filters,
     * an agent's try, a job read back. */
    hello(0);
    hello(3);
    watch(0);
    job_new(0, TJ_COPY, TJ_ASK, 0, "/b/dst", "/a/src");
    files(0, 1, 0, TX_FILTER_ALL);
    files(0, 1, 2, TX_FILTER_ITEM);             /* one item by its number (K931) */
    files(3, 1, 0xFFFFFFFFu, TX_FILTER_ITEM);
    file_act(0, 1, 2, TX_FILE_SKIP);
    file_act(0, 1, 3, TX_FILE_LAST);
    file_act(0, 1, 1, TX_FILE_STOP);
    file_act(3, 1, 1, TX_FILE_SKIP);
    ticks(4);
    files(0, 1, 0, TX_FILTER_ASIDE);
    file_act(0, 1, 2, TX_FILE_UNDO);
    files(3, 1, 1, TX_FILTER_LEFT);
    ticks(4);
    save(dir);

    make_job(&a, TJ_COPY, 3, "/b/dst", "/a/src", 0);
    byte('J');
    byte(1);
    journal(3, &a, 0);
    hello(0);
    ref(0, TX_PAUSE, 3);
    files(0, 3, 0, TX_FILTER_LEFT);
    file_act(0, 3, 1, TX_FILE_LAST);
    file_act(0, 3, 2, TX_FILE_SKIP);
    ref(0, TX_RESUME, 3);
    ticks(6);
    files(0, 3, 0, TX_FILTER_ALL);
    save(dir);
    tj_free(&a);
    printf("%u seeds\n", seeds);
    return 0;
}
