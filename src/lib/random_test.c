/*
 * random_test.c - the kernel's random generator (lib/random.h): seeded
 * at boot, the health checks on its sources, the two ways to ask, and
 * output that is at least not obviously wrong (the statistics can't
 * prove randomness; they catch a generator that is broken).
 */
#include "test/ktest.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/bits.h"
#include "lib/errno.h"

KTEST(random_is_seeded_at_boot)
{
    struct random_stats st;
    random_get_stats(&st);
    KCHECK(st.ready);
    KCHECK(random_ready());
    KCHECK(st.credited_bits >= 256);
    KCHECK(st.reseeds >= 1);
    KCHECK(!st.cpu_broken);
    /* Seeded from somewhere real: the CPU's source or the jitter. */
    KCHECK(st.cpu_words > 0 || st.jitter_bits >= 256);
}

KTEST(random_source_health_checks)
{
    /* Timing deltas: a repeat or a constant step carries nothing. */
    KCHECK(!random_jitter_sample_ok(0, 5, 3));
    KCHECK(!random_jitter_sample_ok(7, 7, 3));
    KCHECK(!random_jitter_sample_ok(9, 7, 5));     /* +2, +2: a counter */
    KCHECK(random_jitter_sample_ok(10, 7, 5));
    KCHECK(random_jitter_sample_ok(3, 7, 5));
    /* The CPU's words: the same value twice in a row is a broken source. */
    KCHECK(random_cpu_value_repeats(0x1234, 0x1234));
    KCHECK(!random_cpu_value_repeats(0x1234, 0x1235));
}

KTEST(random_secure_requests_answer_once_seeded)
{
    uint8_t a[64], b[64];
    memset(a, 0, sizeof a);
    memset(b, 0, sizeof b);
    KCHECK_EQ(random_bytes_secure(a, sizeof a, 0), 0);  /* ready: no wait */
    KCHECK_EQ(random_bytes_secure(b, sizeof b, 0), 0);
    KCHECK(memcmp(a, b, sizeof a) != 0);
    KCHECK_EQ(random_bytes_secure(NULL, 0, 0), 0);      /* a readiness check */
}

KTEST(random_output_looks_random)
{
    static uint8_t buf[65536];
    random_bytes(buf, sizeof buf);
    /* Bits: 524288 of them, half set within 6 standard deviations
     * (sigma = 362): a stuck or biased generator fails, a good one
     * practically never does. */
    uint64_t ones = 0;
    for (size_t i = 0; i < sizeof buf; i += 8) {
        uint64_t w;
        memcpy(&w, buf + i, 8);
        ones += popcount64(w);
    }
    KCHECK(ones > 262144 - 2200 && ones < 262144 + 2200);
    /* Bytes: every value turns up (expected 256 times each). */
    static uint32_t counts[256];
    memset(counts, 0, sizeof counts);
    for (size_t i = 0; i < sizeof buf; i++)
        counts[buf[i]]++;
    for (int v = 0; v < 256; v++)
        KCHECK(counts[v] > 128 && counts[v] < 400);
    /* Two requests of the same size never repeat (fast key erasure: a
     * new key each time), nor does a request repeat inside itself. */
    uint8_t x[32], y[32];
    random_bytes(x, sizeof x);
    random_bytes(y, sizeof y);
    KCHECK(memcmp(x, y, sizeof x) != 0);
    KCHECK(memcmp(buf, buf + 32768, 64) != 0);
    /* Odd sizes and sizes over one chunk come out whole. */
    uint8_t odd[77];
    memset(odd, 0, sizeof odd);
    random_bytes(odd, sizeof odd);
    KCHECK(memcmp(odd + 64, "\0\0\0\0\0\0\0\0\0\0\0\0\0", 13) != 0);
}
