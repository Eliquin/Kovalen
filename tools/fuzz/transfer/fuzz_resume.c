/*
 * fuzz_resume.c - the transfer engine resuming a hostile journal
 * (user/transfer/engine.c on the in-memory disk of
 * tests/host/transfer_engine_test.c, which this file includes).
 *
 * A job's journal is read back after a crash; its file is in the
 * person's own folder, so anything the person's programs can write may
 * be in it (docs/TRANSFERS.md sections 7 and 10b, I-8). Whatever it says,
 * the engine may only act inside the job it describes:
 *  - nothing outside the destination and the Trash is made or changed;
 *  - nothing is removed except at or below the job's own sources, and
 *    only by a move or a delete;
 *  - no path the engine makes climbs out of its folder handle (the disk
 *    aborts on "..", "." or a leading "/": see full() under TRANSFER_FUZZ);
 *  - every handle is closed again, and nothing crashes or leaks.
 *
 * The input's first byte picks the world (one volume or two) and a fault
 * the disk will give; the second, the decisions taken for what waits;
 * the rest is the journal.
 */
#define TRANSFER_FUZZ 1
#include "../../../tests/host/transfer_engine_test.c"

#define MUST(c) do { if (!(c)) abort(); } while (0)

struct seen_node {
    char     path[TJ_PATH_MAX];
    uint8_t  kind;
    uint64_t hash;
    char     target[TJ_PATH_MAX];
};
static struct seen_node before[NODES];
static unsigned before_count;

static uint64_t hash_of(const struct node *n)
{
    uint64_t h = 1469598103934665603ull;            /* FNV-1a */
    for (size_t i = 0; n->data != NULL && i < n->size; i++)
        h = (h ^ n->data[i]) * 1099511628211ull;
    return h ^ (uint64_t)n->mtime ^ ((uint64_t)n->mode << 40);
}

static bool at_or_under(const char *path, const char *top)
{
    size_t n = strlen(top);
    if (strcmp(top, "/") == 0)
        return true;
    return strncmp(path, top, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

static const struct { enum op op; int err; } fault_menu[] = {
    { 0, 0 }, { F_CREATE, -EIO }, { F_RENAME, -EEXIST }, { F_UNLINK, -EACCES },
    { F_READ, -EIO }, { F_WRITE, -ENOSPC }, { F_SYNC, -EIO }, { F_LSTAT, -ENOENT },
    { F_OPEN_DIR, -EACCES }, { F_MKDIR, -EEXIST }, { F_REPLACE, -ESTALE },
    { F_JOURNAL_WRITE, -EIO }, { F_TRASH, -EXDEV }, { F_SYNC_DIR, -EIO },
    { F_RMDIR, -ENOTEMPTY }, { F_SYMLINK, -EPERM },
};

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2)
        return 0;
    uint8_t setup = data[0], choose = data[1];
    world((setup & 1) != 0);
    size_t f = (setup >> 1) % (sizeof fault_menu / sizeof fault_menu[0]);
    if (fault_menu[f].op != 0)
        add_fault(fault_menu[f].op, NULL, fault_menu[f].err, (setup >> 5) & 3, 2);

    char *copy = malloc(size - 2 > 0 ? size - 2 : 1);
    MUST(copy != NULL);
    memcpy(copy, data + 2, size - 2);
    struct tj_job j;
    bool truncated;
    uint32_t bad;
    int r = tj_replay(&j, copy, size - 2, &truncated, &bad);
    free(copy);
    if (r < 0)
        return 0;
    j.recording = true;

    before_count = 0;
    for (int i = 0; i < NODES; i++)
        if (nodes[i].used) {
            struct seen_node *s = &before[before_count++];
            memcpy(s->path, nodes[i].path, sizeof s->path);
            memcpy(s->target, nodes[i].target, sizeof s->target);
            s->kind = nodes[i].kind;
            s->hash = hash_of(&nodes[i]);
        }

    struct te_engine e;
    if (te_open(&e, &j, &memfs) == 0) {
        e.retry_base_ms = 1;
        for (int round = 0; round < 4; round++) {
            enum te_result res = te_run(&e);
            if (res == TE_FINISHED || res == TE_FAILED || res == TE_CANCELLED)
                break;
            if (res == TE_WAITING_FOR_YOU)
                for (uint32_t id = 0; id < j.count; id++)
                    if (j.items[id].state == TJ_ASIDE)
                        (void)tj_set_decision(&j, id, (enum tj_decision)
                                              (1 + (choose + id + round) % TJ_DECIDE_MAX));
        }
        te_close(&e);
    }
    MUST(open_handles() == 0);

    /* What is there now: new or changed only in the destination or the
     * Trash. */
    for (int i = 0; i < NODES; i++) {
        if (!nodes[i].used)
            continue;
        if ((j.op != TJ_DELETE && at_or_under(nodes[i].path, j.dest)) ||
            at_or_under(nodes[i].path, "/trash"))
            continue;
        bool same = false;
        for (unsigned b = 0; b < before_count && !same; b++)
            same = strcmp(before[b].path, nodes[i].path) == 0 &&
                   before[b].kind == nodes[i].kind && before[b].hash == hash_of(&nodes[i]) &&
                   strcmp(before[b].target, nodes[i].target) == 0;
        MUST(same);
    }
    /* What is gone: only the job's own sources, by a move or a delete
     * (or what the destination held, which a Replace may take). */
    for (unsigned b = 0; b < before_count; b++) {
        if (find(before[b].path) != NULL)
            continue;
        if (j.op != TJ_DELETE && at_or_under(before[b].path, j.dest))
            continue;
        bool source = false;
        for (uint32_t s = 0; s < j.source_count && !source; s++)
            source = at_or_under(before[b].path, j.sources[s]);
        MUST(source && (j.op == TJ_MOVE || j.op == TJ_DELETE));
    }
    tj_free(&j);
    return 0;
}
