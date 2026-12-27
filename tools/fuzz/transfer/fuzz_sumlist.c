/*
 * fuzz_sumlist.c - a checksum list (user/transfer/sumlist.c, TR5 step 4)
 * with hostile bytes. A check job (TJ_CHECK) reads a b2sum list the
 * person picked; anyone who could write to it may have put anything in
 * it, so its bytes are hostile.
 *
 * Each line through tl_parse: it answers 1, 0, -EINVAL or -ENAMETOOLONG
 * only; a path it accepts is a clean relative one (tj_path_ok on "/" and
 * the path, never "..", never absolute), shorter than TJ_PATH_MAX - 1,
 * and tl_line's line for that sum and path reads back the same. Then the
 * whole input is the list of a check job on the engine test's in-memory
 * disk: it ends (finished, paused or waiting), every handle is closed,
 * and nothing on the disk changed - a check only reads.
 */
#define TRANSFER_FUZZ 1
#include "../../../tests/host/transfer_engine_test.c"
#include "transfer/sumlist.h"

#define MUST(c) do { if (!(c)) abort(); } while (0)

static void parse_line(const char *line, size_t len)
{
    uint8_t sum[TJ_SUM_SIZE], again[TJ_SUM_SIZE];
    char path[TJ_PATH_MAX], back[TJ_PATH_MAX];
    int r = tl_parse(line, len, sum, path);
    MUST(r == 1 || r == 0 || r == -EINVAL || r == -ENAMETOOLONG);
    if (r != 1)
        return;
    size_t n = strlen(path);
    MUST(n > 0 && n < TJ_PATH_MAX - 1 && path[0] != '/');
    char full[TJ_PATH_MAX + 1];
    full[0] = '/';
    memcpy(full + 1, path, n + 1);
    MUST(tj_path_ok(full));
    char out[TL_LINE_MAX];
    int w = tl_line(sum, path, out, sizeof out);
    MUST(w > 0 && out[w - 1] == '\n');
    MUST(tl_parse(out, (size_t)w - 1, again, back) == 1);
    MUST(memcmp(sum, again, sizeof sum) == 0 && strcmp(path, back) == 0);
}

static uint64_t node_hash(const struct node *n)
{
    uint64_t h = 1469598103934665603ull ^ n->kind ^ n->size;
    for (size_t i = 0; n->data != NULL && i < n->size; i++)
        h = (h ^ n->data[i]) * 1099511628211ull;
    return h;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    const char *text = (const char *)data;
    for (size_t start = 0; start <= size;) {
        size_t end = start;
        while (end < size && text[end] != '\n')
            end++;
        if (end - start <= TL_READ_MAX + 8) {
            parse_line(text + start, end - start);
        } else {
            uint8_t sum[TJ_SUM_SIZE];
            char path[TJ_PATH_MAX];
            MUST(tl_parse(text + start, end - start, sum, path) == -ENAMETOOLONG);
        }
        start = end + 1;
    }

    world(false);
    struct node *list = make("/dst/list.b2sum", TJ_FILE);
    MUST(list != NULL);
    list->size = list->capacity = size;
    list->data = malloc(size > 0 ? size : 1);
    MUST(list->data != NULL);
    if (size > 0)
        memcpy(list->data, data, size);
    static uint64_t before[NODES];
    for (int i = 0; i < NODES; i++)
        before[i] = nodes[i].used ? node_hash(&nodes[i]) : 0;

    struct tj_job j;
    MUST(tj_init(&j, TJ_CHECK, TJ_ASK, 0, 9, "/dst/list.b2sum", true) == 0);
    MUST(tj_add_source(&j, "/src") == 0);
    struct te_engine e;
    if (te_open(&e, &j, &memfs) == 0) {
        e.retry_base_ms = 1;
        enum te_result res = te_run(&e);
        MUST(res == TE_FINISHED || res == TE_PAUSED || res == TE_WAITING_FOR_YOU);
        for (uint32_t id = 0; id < j.count; id++)
            MUST(j.items[id].reason != TJ_REASON_DIFFERS || j.items[id].kind == TJ_FILE);
        te_close(&e);
    }
    tj_free(&j);
    MUST(open_handles() == 0);
    for (int i = 0; i < NODES; i++)
        MUST(!nodes[i].used || node_hash(&nodes[i]) == before[i]);
    return 0;
}
