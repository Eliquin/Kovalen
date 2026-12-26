/*
 * make_seeds.c - seeds for the transfer fuzzers: real journals, written
 * by the engine on the in-memory disk of tests/host/transfer_engine_test.c
 * (copies on one volume and two, moves, a delete, conflicts with each
 * rule, a decision, a job paused half way, undos that leave files: TR5's
 * sum, old and left records), each cut after every line as
 * a crash would leave it. Nothing binary is kept in git: the build makes
 * these.
 *
 *   make_seeds JOURNAL_DIR RESUME_DIR
 *
 * JOURNAL_DIR gets the journals as they are; RESUME_DIR the same with the
 * resume fuzzer's two leading bytes (world and fault, decisions).
 */
#define TRANSFER_FUZZ 1
#define TRANSFER_UNDO_HELPERS 1
#include "../../../tests/host/transfer_engine_test.c"

static unsigned seeds;

static void save(const char *dir, const char *prefix, size_t prefix_size,
                 const char *text, size_t size)
{
    char path[512];
    snprintf(path, sizeof path, "%s/seed-%04u", dir, seeds);
    FILE *f = fopen(path, "wb");
    if (f == NULL || fwrite(prefix, 1, prefix_size, f) != prefix_size ||
        fwrite(text, 1, size, f) != size || fclose(f) != 0) {
        fprintf(stderr, "make_seeds: can't write %s\n", path);
        exit(1);
    }
}

/* The journal written so far, cut after each line (and whole). */
static void save_cuts(const char *jdir, const char *rdir, uint8_t setup)
{
    char prefix[2] = { (char)setup, (char)(seeds * 7) };
    for (size_t at = 0; at < journal_size; at++)
        if (journal[at] == '\n' || at + 1 == journal_size) {
            save(jdir, NULL, 0, journal, at + 1);
            save(rdir, prefix, 2, journal, at + 1);
            seeds++;
        }
}

static void job(const char *jdir, const char *rdir, bool two, enum tj_op op,
                enum tj_conflict rule, bool pause, bool clash)
{
    world(two);
    if (clash)
        put_file("/dst/x.txt", "old", 1600000000);
    struct run r;
    const char *const one[] = { "/src/photos", "/src/x.txt", NULL };
    if (start(&r, op, rule, op == TJ_COPY ? TJ_VERIFY : 0, one, &memfs) != 0) {
        fprintf(stderr, "make_seeds: a job didn't start\n");
        exit(1);
    }
    if (pause)
        te_request_pause(&r.e);
    enum te_result res = te_run(&r.e);
    if (res == TE_WAITING_FOR_YOU) {
        for (uint32_t id = 0; id < r.job.count; id++)
            if (r.job.items[id].state == TJ_ASIDE)
                (void)tj_set_decision(&r.job, id, TJ_DECIDE_KEEP_BOTH);
        (void)te_run(&r.e);
    }
    finish(&r);
    save_cuts(jdir, rdir, (uint8_t)(two ? 1 : 0));
}

/* A job, then its undo (TR5) with one file changed and one gone, so the
 * undo's journal has `left` records beside the sums it was given. */
static void undo_job(const char *jdir, const char *rdir, bool two, enum tj_op op)
{
    world(two);
    struct run r, u;
    const char *const one[] = { "/src/photos", "/src/x.txt", NULL };
    if (start(&r, op, TJ_ASK, 0, one, &memfs) != 0 || te_run(&r.e) != TE_FINISHED) {
        fprintf(stderr, "make_seeds: a job to undo didn't finish\n");
        exit(1);
    }
    struct node *n = find("/dst/photos/a.jpg");
    if (n != NULL && n->size > 0)
        n->data[0] ^= 1;
    if ((n = find("/dst/photos/sub/b.jpg")) != NULL)
        drop(n);
    if (start_undo(&u, &r.job, "/src", &memfs) != 0) {
        fprintf(stderr, "make_seeds: an undo didn't start\n");
        exit(1);
    }
    (void)te_run(&u.e);
    finish(&u);
    finish(&r);
    save_cuts(jdir, rdir, (uint8_t)(two ? 1 : 0));
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: make_seeds JOURNAL_DIR RESUME_DIR\n");
        return 2;
    }
    job(argv[1], argv[2], true, TJ_COPY, TJ_ASK, false, false);
    job(argv[1], argv[2], true, TJ_COPY, TJ_ASK, false, true);
    job(argv[1], argv[2], false, TJ_COPY, TJ_REPLACE, false, true);
    job(argv[1], argv[2], false, TJ_MOVE, TJ_ASK, false, false);
    job(argv[1], argv[2], true, TJ_MOVE, TJ_KEEP_BOTH, false, true);
    job(argv[1], argv[2], true, TJ_COPY, TJ_ASK, true, false);
    job(argv[1], argv[2], false, TJ_DELETE, TJ_ASK, false, false);
    undo_job(argv[1], argv[2], true, TJ_COPY);
    undo_job(argv[1], argv[2], true, TJ_MOVE);
    undo_job(argv[1], argv[2], false, TJ_MOVE);
    fs_reset();
    printf("make_seeds: %u journals\n", seeds);
    return 0;
}
