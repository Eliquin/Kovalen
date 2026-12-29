/*
 * fuzz_seal.c - transferk's journal seal (user/transfer/seal.c, K814) with
 * hostile bytes. A journal sits in the person's own folder, where their
 * programs (and an agent with a grant there) can write anything; the seal
 * is what decides whether transferk takes it as its own.
 *
 * Whatever the bytes: ts_seal_open stays inside them and answers 0 or
 * -EPROTO only; when it says 0, what it gives is whole lines and lies
 * within what it read. Then the input's own lines (its seal lines left
 * out) are sealed by the fuzzer: that always opens and gives exactly
 * those bytes back, and with one byte flipped it never opens whole.
 */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "transfer/seal.h"

#define MUST(c) do { if (!(c)) abort(); } while (0)

static const uint8_t key[TS_SEAL_KEY_SIZE] = { 0x4b, 0x6f, 0x76, 0x61, 0x6c, 0x65, 0x6e };

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char *records;
    size_t n, upto;
    struct ts_seal state;
    int r = ts_seal_open(key, "real:/config/transfers", 42, (const char *)data, size, &records, &n, &upto, &state);
    MUST(r == 0 || r == -EPROTO);
    if (r == 0) {
        MUST(upto <= size && n <= upto);
        MUST(n == 0 || records[n - 1] == '\n');
        free(records);
        ts_seal_wipe(&state);
    }

    /* The input as records (its lines that aren't seal lines), sealed by
     * us: it opens and gives them back; flipped, it doesn't. */
    char *own = malloc(size + TS_SEAL_LINE_SIZE + 1);
    MUST(own != NULL);
    size_t used = 0;
    for (size_t at = 0; at < size;) {
        const char *line = (const char *)data + at;
        const char *nl = memchr(line, '\n', size - at);
        if (nl == NULL)
            break;
        size_t len = (size_t)(nl - line) + 1;
        if (!(len >= 5 && memcmp(line, TS_SEAL_PREFIX, 5) == 0)) {
            memcpy(own + used, line, len);
            used += len;
        }
        at += len;
    }
    struct ts_seal s;
    ts_seal_init(&s, key, "real:/config/transfers", 42);
    ts_seal_add(&s, own, used);
    ts_seal_line(&s, own + used);
    ts_seal_wipe(&s);
    r = ts_seal_open(key, "real:/config/transfers", 42, own, used + TS_SEAL_LINE_SIZE, &records, &n, &upto, NULL);
    MUST(r == 0 && n == used && upto == used + TS_SEAL_LINE_SIZE &&
         memcmp(records, own, used) == 0);
    free(records);
    if (used > 0) {
        own[size % used] ^= 0x01;
        r = ts_seal_open(key, "real:/config/transfers", 42, own, used + TS_SEAL_LINE_SIZE, &records, &n, &upto, NULL);
        /* A flip that made a record line into a seal line, or broke a line
         * in two, still changes what is hashed: never the same tag. */
        MUST(r == -EPROTO || (r == 0 && n < used));
        if (r == 0)
            free(records);
    }
    free(own);
    return 0;
}
