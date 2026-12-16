/*
 * fuzz_logchain.c - the security store's log chain (lib/log_chain.h; G8c)
 * read from hostile files: `security verify` reads logs anyone with the
 * disk may have changed, and the writers read the end of the same files
 * before they append.
 *
 * Input: a log's bytes (the first byte, mod 4, says where to split them
 * into an old copy and the log). Checked:
 *   - log_chain_verify_line over every line, in blocks of exactly the
 *     line's size (AddressSanitizer: nothing read outside a line), with
 *     its counts consistent (no more linked lines than lines, a first
 *     problem only at a line that exists);
 *   - log_chain_scan_tail of the whole and of the last LOG_CHAIN_TAIL
 *     bytes, then the writer's seal of new lines after it: the new lines
 *     never add a broken link or a restart when the end was known and
 *     what was after the last link could be attested - and add exactly
 *     one break when it could not (more than a power cut leaves). That
 *     is the writer and the checker agreeing on every input.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "lib/log_chain.h"

const char *fuzz_target_name = "logchain";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "logchain: broken promise: %s\n", #c); abort(); } } while (0)

/* Feed text[0..size) as the lines of `file`, each in a block of its own. */
static void feed(struct log_chain_verify *v, const char *file, const char *text, size_t size)
{
    uint64_t number = 0;
    size_t start = 0;
    for (size_t i = 0; i <= size; i++) {
        bool newline = i < size && text[i] == '\n';
        if (!newline && i < size)
            continue;
        if (i == size && start == size)
            break;
        size_t n = i - start;
        char *line = malloc(n + 1);
        CHECK(line != NULL);
        memcpy(line, text + start, n);
        log_chain_verify_line(v, file, ++number, line, n, newline);
        free(line);
        start = i + 1;
    }
}

static void verify(struct log_chain_verify *v, const char *text, size_t size, size_t split)
{
    log_chain_verify_begin(v);
    feed(v, "x.log.old", text, split);
    feed(v, "x.log", text + split, size - split);
    log_chain_verify_end(v);
    CHECK(v->linked <= v->lines);
    CHECK(v->broken == 0 || (v->first_broken.line >= 1 && v->first_broken.line <= v->lines));
    CHECK(v->restarts == 0 || v->first_restart.line >= 1);
    CHECK(v->cut == 0 || v->first_cut.line >= 1);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size == 0)
        return 0;
    unsigned mode = data[0] % 4;
    const char *text = (const char *)data + 1;
    size -= 1;
    /* Split at a line boundary near the middle, or not at all. */
    size_t split = 0;
    if (mode >= 2 && size > 0) {
        const char *nl = memchr(text, '\n', size / 2 + 1);
        split = nl != NULL ? (size_t)(nl - text) + 1 : 0;
    }
    char *copy = malloc(size + 1);
    CHECK(copy != NULL);
    memcpy(copy, text, size);

    struct log_chain_verify before;
    verify(&before, copy, size, split);

    /* The end, read as a writer reads it: the whole file, or its tail. */
    struct log_chain_end end;
    bool whole = mode % 2 == 0 || size <= LOG_CHAIN_TAIL;
    size_t from = whole ? 0 : size - LOG_CHAIN_TAIL;
    log_chain_scan_tail(copy + from, size - from, whole, &end);
    CHECK(end.stray <= size);

    static const char lines[] = "2026-12-16 10:00:00 login uid=1000 pid=7 alice: ok\n"
                                "2026-12-16 10:00:01 logout uid=1000 pid=7 alice\n";
    size_t need = log_chain_sealed_size(lines, sizeof lines - 1, &end);
    char *grown = malloc(size + need + 1);
    CHECK(grown != NULL);
    memcpy(grown, copy, size);
    struct log_chain chain = end.chain;
    size_t n = log_chain_seal(&chain, &end, lines, sizeof lines - 1, grown + size, need);
    CHECK(n > 0 && n <= need);
    CHECK(chain.known);

    struct log_chain_verify after;
    verify(&after, grown, size + n, split);
    /* Only when the writer saw the whole file does it know every line
     * after the last link (a tail may start inside a long line). */
    if (whole && split == 0) {
        if (!end.chain.known || end.stray == 0 || end.attestable) {
            CHECK(after.broken == before.broken);
            CHECK(after.restarts == before.restarts + (end.chain.known || before.linked == 0 ? 0 : 1));
        } else {
            CHECK(after.broken == before.broken + 1);
        }
        CHECK(after.linked >= before.linked + 2);
        CHECK(!after.cut_at_end);
    }
    free(grown);
    free(copy);
    return 0;
}
