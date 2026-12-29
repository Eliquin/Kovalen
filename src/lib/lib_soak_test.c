/*
 * lib_soak_test.c - src/lib together, for a long time (K469): does
 * anything get slower or bigger the longer the kernel runs?
 *
 * WORKERS threads each repeat one ROUND of mixed library work, the same
 * round every time, and check every answer:
 *   - formatting: ksnprintf of numbers, strings, widths and a cut-off
 *     buffer, compared with the text it must give;
 *   - strings: memmove over overlapping halves, memcmp, strlcpy, strstr,
 *     strchr and strrchr on a 1 KiB buffer, checked against what was put
 *     there;
 *   - crypto: SHA-256 and BLAKE2b of the buffer at once and in uneven
 *     pieces (the same digest), HMAC-SHA256 twice (the same), AES-XTS
 *     encrypt then decrypt (the text comes back, and differs between),
 *     ChaCha20 blocks for two counters (repeatable, different);
 *   - random: random_bytes (never two equal 32-byte outputs in a row);
 *   - the heap: kmalloc/krealloc/kfree of sizes from 16 bytes to 3 pages;
 *   - the log: every LOG_EVERY_MS one klog line per worker, read back
 *     from the stream (klog_stream_read) by the same worker (by time, so
 *     an hour's soak logs thousands of lines, not millions).
 * The run is cut into BUCKETS stretches of time; each worker adds up its
 * rounds and their time per stretch (fixed memory however long it runs),
 * and the test thread samples the heap (kheap_get_stats). Afterwards:
 *   - no wrong answer, no worker failed;
 *   - TIME: each round is timed next to a YARDSTICK (fixed work in
 *     registers, no library state), so a host that slows the machine for
 *     a while (other virtual machines) slows both. Per stretch, the
 *     FASTEST round is set against the FASTEST yardstick: a time slice
 *     given to another thread, or a host stall, lands inside some rounds
 *     and some yardsticks but never makes one faster, so the minimum is
 *     the work itself (a sum or mean is mostly the luck of the
 *     preemption, and a short yardstick's luck differs from a long
 *     round's: a run under load once measured the yardstick 4.7 times
 *     faster at the end than at the start, when the rounds were only
 *     1.4 times slower - K469). The median of that ratio over the last
 *     tenth of the stretches is at most SLOWER_MAX times that of the
 *     first tenth (after the first stretch, the warm-up). A real
 *     degradation slows every round, the fastest too;
 *   - HEAP: the most heap in use in the last tenth is within HEAP_SLACK
 *     of the most in the first tenth, and every heap object and page
 *     came back (mem_settle_like).
 * A real degradation (a list that grows per call, a leak per log line)
 * grows without end, so the long run shows it; the bounds only have to
 * absorb noise.
 *
 * HOW LONG: SOAK_DEFAULT_S seconds in `make test` (a short check that the
 * soak itself works); the boot option ktest.soak=SECONDS runs it longer:
 * `make test-soak SOAK_SECONDS=3600` (GNUmakefile; at most SOAK_MAX_S).
 */
#include <stdint.h>
#include "test/ktest.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/sha256.h"
#include "lib/blake2b.h"
#include "lib/aes_xts.h"
#include "lib/chacha20.h"
#include "lib/random.h"
#include "lib/errno.h"
#include "mm/kheap.h"
#include "mm/leakcheck.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "boot/boot_info.h"

#define WORKERS         3
#define SOAK_DEFAULT_S  4
#define SOAK_MAX_S      (24u * 3600u)
#define BUCKETS         40              /* the run cut into this many     */
#define LOG_EVERY_MS    500             /* one log line per worker per    */
#define BUF_SIZE        1024
#define SLOWER_MAX      2               /* last tenth vs first tenth      */
#define CALIBRATE_STEPS 20000           /* the yardstick's work per round */
#define HEAP_SLACK      (256u * 1024u)  /* bytes of noise (other threads) */
#define HEAP_SAMPLES    4096

struct soak_worker {
    int      id;
    uint64_t start_ns, stop_ns;     /* run until timer_uptime_ns() is past */
    uint64_t bucket_ns[BUCKETS];    /* time spent in rounds, per stretch  */
    uint64_t bucket_rounds[BUCKETS];/* rounds begun in that stretch       */
    uint64_t bucket_yard_ns[BUCKETS];/* the yardstick's time there        */
    uint64_t bucket_min_ns[BUCKETS];/* the fastest round there (0: none)  */
    uint64_t bucket_min_yard_ns[BUCKETS];/* the fastest yardstick there  */
    uint64_t sink;                  /* the yardstick's result (kept)      */
    uint64_t done;                  /* all rounds                         */
    int      failures;
    char     failed_at[64];
    uint8_t  buf[BUF_SIZE], other[BUF_SIZE], back[BUF_SIZE];
    uint8_t  last_random[32];
};

static void soak_fail(struct soak_worker *w, const char *what)
{
    if (w->failures++ == 0)
        strlcpy(w->failed_at, what, sizeof w->failed_at);
}

static bool round_formatting(uint64_t n)
{
    char out[96];
    size_t len = ksnprintf(out, sizeof out, "%d|%u|%x|%5s|%-3d|%lu", -42, 4000000000u,
                           0xbeefu, "ab", 7, (unsigned long)18446744073709551615ull);
    if (len != strlen(out) || strcmp(out, "-42|4000000000|beef|   ab|7  |18446744073709551615") != 0)
        return false;
    /* A buffer too small: cut, still terminated, the full length told. */
    char small[8];
    len = ksnprintf(small, sizeof small, "round %lu of the soak", (unsigned long)n);
    if (small[sizeof small - 1] != '\0' || strlen(small) != sizeof small - 1 ||
        memcmp(small, "round ", 6) != 0)
        return false;
    char whole[64];
    if (ksnprintf(whole, sizeof whole, "round %lu of the soak", (unsigned long)n) != len)
        return false;
    return true;
}

static bool round_strings(struct soak_worker *w, uint64_t n)
{
    for (size_t i = 0; i < BUF_SIZE; i++)
        w->buf[i] = (uint8_t)(i * 31u + n);
    memcpy(w->other, w->buf, BUF_SIZE);
    if (memcmp(w->other, w->buf, BUF_SIZE) != 0)
        return false;
    /* Overlapping moves both ways bring back the original. */
    memmove(w->buf + 100, w->buf, BUF_SIZE - 100);
    memmove(w->buf, w->buf + 100, BUF_SIZE - 100);
    if (memcmp(w->buf, w->other, BUF_SIZE - 100) != 0)
        return false;
    memcpy(w->buf, w->other, BUF_SIZE);
    /* Text functions on a known string. */
    char text[128];
    if (strlcpy(text, "lib soak: find the needle in this haystack, needle twice", sizeof text) !=
        56)
        return false;
    const char *found = strstr(text, "needle");
    if (found == NULL || found - text != 19 || strrchr(text, 'n') - text != 44 ||
        strchr(text, ':') - text != 8 || strstr(text, "pin") != NULL)
        return false;
    char cut[10];
    if (strlcpy(cut, text, sizeof cut) != 56 || strlen(cut) != 9)
        return false;
    return true;
}

static bool round_crypto(struct soak_worker *w, uint64_t n)
{
    uint8_t a[SHA256_SIZE], b[SHA256_SIZE];
    sha256(w->buf, BUF_SIZE, a);
    struct sha256 s;
    sha256_init(&s);
    size_t step = 1 + (size_t)(n % 97);
    for (size_t at = 0; at < BUF_SIZE; at += step)
        sha256_update(&s, w->buf + at, at + step <= BUF_SIZE ? step : BUF_SIZE - at);
    sha256_final(&s, b);
    if (memcmp(a, b, sizeof a) != 0)
        return false;

    uint8_t c[BLAKE2B_SIZE], d[BLAKE2B_SIZE];
    blake2b(w->buf, BUF_SIZE, c);
    struct blake2b bs;
    blake2b_init(&bs);
    blake2b_update(&bs, w->buf, 1000);
    blake2b_update(&bs, w->buf + 1000, BUF_SIZE - 1000);
    blake2b_final(&bs, d);
    if (memcmp(c, d, sizeof c) != 0)
        return false;

    hmac_sha256("soak key", 8, w->buf, 512, a);
    hmac_sha256("soak key", 8, w->buf, 512, b);
    if (!constant_time_equal(a, b, sizeof a))
        return false;

    uint8_t key[AES_XTS_KEY];
    for (size_t i = 0; i < sizeof key; i++)
        key[i] = (uint8_t)(i + 1 + (uint8_t)w->id);
    struct aes_xts x;
    if (aes_xts_init(&x, key) != 0)
        return false;
    bool ok = aes_xts_encrypt(&x, n, 512, BUF_SIZE / 512, w->buf, w->other) == 0 &&
              memcmp(w->other, w->buf, BUF_SIZE) != 0 &&
              aes_xts_decrypt(&x, n, 512, BUF_SIZE / 512, w->other, w->back) == 0 &&
              memcmp(w->back, w->buf, BUF_SIZE) == 0;
    aes_xts_wipe(&x);
    secure_zero(key, sizeof key);
    if (!ok)
        return false;

    uint8_t ck[CHACHA20_KEY_SIZE] = { 1, 2, 3 }, nonce[CHACHA20_NONCE_SIZE] = { 9 };
    uint8_t b1[CHACHA20_BLOCK_SIZE], b2[CHACHA20_BLOCK_SIZE], b3[CHACHA20_BLOCK_SIZE];
    chacha20_block(ck, (uint32_t)n, nonce, b1);
    chacha20_block(ck, (uint32_t)n, nonce, b2);
    chacha20_block(ck, (uint32_t)n + 1, nonce, b3);
    return memcmp(b1, b2, sizeof b1) == 0 && memcmp(b1, b3, sizeof b1) != 0;
}

static bool round_random(struct soak_worker *w)
{
    uint8_t now[32];
    random_bytes(now, sizeof now);
    bool differs = memcmp(now, w->last_random, sizeof now) != 0;
    memcpy(w->last_random, now, sizeof now);
    return differs;
}

static bool round_heap(uint64_t n)
{
    static const size_t sizes[] = { 16, 40, 200, 1000, 3000, 4096, 9000, 12288 };
    void *held[sizeof sizes / sizeof sizes[0]];
    size_t count = sizeof sizes / sizeof sizes[0];
    bool ok = true;
    for (size_t i = 0; i < count; i++) {
        held[i] = kmalloc(sizes[(i + n) % count]);
        if (held[i] == NULL)
            ok = false;
        else
            memset(held[i], (int)i, sizes[(i + n) % count]);
    }
    /* Grow one, keeping its bytes. */
    if (held[0] != NULL) {
        size_t old = sizes[n % count];
        uint8_t *bigger = krealloc(held[0], old * 2);
        if (bigger == NULL)
            ok = false;
        else {
            held[0] = bigger;
            for (size_t i = 0; i < old; i++)
                if (bigger[i] != 0) {
                    ok = false;
                    break;
                }
        }
    }
    for (size_t i = 0; i < count; i++)
        kfree(held[i]);
    return ok;
}

static bool round_log(struct soak_worker *w, uint64_t n)
{
    uint64_t pos = klog_stream_position();
    klog_detail("lib soak: worker %d round %lu", w->id, (unsigned long)n);
    /* Our line is in the stream after `pos` (other lines may be too). */
    char text[1024];
    uint64_t lost = 0;
    char want[64];
    ksnprintf(want, sizeof want, "worker %d round %lu", w->id, (unsigned long)n);
    for (int tries = 0; tries < 8; tries++) {
        size_t got = klog_stream_read(&pos, text, sizeof text - 1, &lost);
        if (got == 0)
            break;
        text[got] = '\0';
        if (strstr(text, want) != NULL)
            return true;
    }
    return lost > 0;                    /* overrun by others: not ours to judge */
}

/* The yardstick: fixed work that touches no library state (a xorshift
 * loop in registers). Timed next to each round, so a host that runs the
 * machine slower for a while slows both alike, and only the library's
 * own slowing changes the ratio between them. */
static uint64_t yardstick(uint64_t x)
{
    x |= 1;
    for (uint32_t i = 0; i < CALIBRATE_STEPS; i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        __asm__ volatile("" : "+r"(x));
    }
    return x;
}

static int soak_worker_run(void *arg)
{
    struct soak_worker *w = arg;
    random_bytes(w->last_random, sizeof w->last_random);
    uint64_t length = w->stop_ns - w->start_ns, next_log = 0;
    for (uint64_t n = 0; timer_uptime_ns() < w->stop_ns; n++) {
        uint64_t t0 = timer_uptime_ns();
        uint64_t into = t0 - w->start_ns;
        if (!round_formatting(n))
            soak_fail(w, "formatting");
        if (!round_strings(w, n))
            soak_fail(w, "strings");
        if (!round_crypto(w, n))
            soak_fail(w, "crypto");
        if (!round_random(w))
            soak_fail(w, "random");
        if (!round_heap(n))
            soak_fail(w, "heap");
        if (into >= next_log) {
            next_log = into + LOG_EVERY_MS * 1000000ull;
            if (!round_log(w, n))
                soak_fail(w, "log");
        }
        uint64_t t1 = timer_uptime_ns();
        w->sink += yardstick(n + w->sink);
        uint64_t t2 = timer_uptime_ns();
        uint64_t bucket = into / (length / BUCKETS + 1);
        if (bucket < BUCKETS) {
            uint64_t round = t1 - t0, yard = t2 - t1;
            w->bucket_ns[bucket] += round;
            w->bucket_yard_ns[bucket] += yard;
            if (w->bucket_rounds[bucket]++ == 0 || round < w->bucket_min_ns[bucket])
                w->bucket_min_ns[bucket] = round;
            if (w->bucket_rounds[bucket] == 1 || yard < w->bucket_min_yard_ns[bucket])
                w->bucket_min_yard_ns[bucket] = yard;
        }
        w->done++;
        if (w->failures > 0)
            break;
    }
    return 0;
}

/* The median over the stretches [from, to) of a worker's fastest round
 * against its fastest yardstick, in thousandths (or, `plain`, of its
 * mean round time in ns, shown only): a median, so one stretch the host
 * stalled throughout doesn't count. */
static uint64_t median_round(const struct soak_worker *w, uint32_t from, uint32_t to, bool plain)
{
    uint64_t mean[BUCKETS];
    uint32_t n = 0;
    for (uint32_t b = from; b < to && b < BUCKETS; b++) {
        if (w->bucket_rounds[b] == 0)
            continue;
        if (plain)
            mean[n++] = w->bucket_ns[b] / w->bucket_rounds[b];
        else if (w->bucket_min_yard_ns[b] > 0)
            mean[n++] = w->bucket_min_ns[b] * 1000 / w->bucket_min_yard_ns[b];
    }
    for (uint32_t i = 1; i < n; i++)    /* at most 10: insertion sort    */
        for (uint32_t j = i; j > 0 && mean[j - 1] > mean[j]; j--) {
            uint64_t x = mean[j];
            mean[j] = mean[j - 1];
            mean[j - 1] = x;
        }
    return n > 0 ? mean[n / 2] : 0;
}

static uint32_t soak_seconds(void)
{
    char v[16];
    if (!boot_cmdline_value(boot_info()->cmdline, "ktest.soak", v, sizeof v) || v[0] == '\0')
        return SOAK_DEFAULT_S;
    uint64_t s = 0;
    for (const char *p = v; *p != '\0'; p++) {
        if (*p < '0' || *p > '9' || s > SOAK_MAX_S)
            return SOAK_DEFAULT_S;      /* not a number: the short run    */
        s = s * 10 + (uint64_t)(*p - '0');
    }
    if (s == 0)
        return SOAK_DEFAULT_S;
    return s > SOAK_MAX_S ? SOAK_MAX_S : (uint32_t)s;
}

KTEST(lib_soak_formatting_log_strings_crypto_and_random_dont_degrade)
{
    uint32_t seconds = soak_seconds();
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);

    static struct soak_worker *workers[WORKERS];
    static uint64_t heap_bytes[HEAP_SAMPLES];
    struct thread *threads[WORKERS] = { 0 };
    uint64_t start = timer_uptime_ns();
    uint64_t stop = start + (uint64_t)seconds * 1000000000ull;
    bool made = true;
    for (int i = 0; i < WORKERS; i++) {
        workers[i] = kzalloc(sizeof *workers[i]);
        if (workers[i] == NULL) {
            made = false;
            break;
        }
        workers[i]->id = i;
        workers[i]->start_ns = start;
        workers[i]->stop_ns = stop;
    }
    if (made)
        for (int i = 0; i < WORKERS; i++) {
            threads[i] = thread_create("lib soak", soak_worker_run, workers[i]);
            made &= threads[i] != NULL;
        }
    KCHECK(made);

    /* Sample the heap while they run, spread over the whole time. */
    uint32_t samples = 0;
    uint64_t period_ms = (uint64_t)seconds * 1000 / HEAP_SAMPLES;
    if (period_ms == 0)
        period_ms = 1;
    while (made && timer_uptime_ns() < stop && samples < HEAP_SAMPLES) {
        struct kheap_stats hs;
        kheap_get_stats(&hs);
        heap_bytes[samples++] = hs.live_bytes;
        thread_sleep_ms(period_ms);
    }
    for (int i = 0; i < WORKERS; i++)
        if (threads[i] != NULL)
            thread_join(threads[i]);

    for (int i = 0; made && i < WORKERS; i++) {
        struct soak_worker *w = workers[i];
        kprintf("(worker %d: %lu rounds) ", i, (unsigned long)w->done);
        if (w->failures > 0)
            kprintf("(worker %d failed in %s) ", i, w->failed_at);
        KCHECK_EQ(w->failures, 0);
        KCHECK(w->done >= BUCKETS);
        /* The first tenth after a warm-up stretch, and the last tenth:
         * the fastest round against the fastest yardstick (what is
         * checked), and the mean round time (shown). */
        uint64_t first = median_round(w, 1, 1 + BUCKETS / 10, false);
        uint64_t last = median_round(w, BUCKETS - BUCKETS / 10, BUCKETS, false);
        kprintf("(mean round %lu -> %lu us; fastest %lu.%03lu -> %lu.%03lu yardsticks) ",
                (unsigned long)(median_round(w, 1, 1 + BUCKETS / 10, true) / 1000),
                (unsigned long)(median_round(w, BUCKETS - BUCKETS / 10, BUCKETS, true) / 1000),
                (unsigned long)(first / 1000), (unsigned long)(first % 1000),
                (unsigned long)(last / 1000), (unsigned long)(last % 1000));
        KCHECK(first > 0 && last > 0);
        KCHECK(last <= first * SLOWER_MAX);
    }
    if (samples >= 20) {
        uint32_t tenth = samples / 10;
        uint64_t first_max = 0, last_max = 0;
        for (uint32_t i = 0; i < tenth; i++)
            first_max = heap_bytes[i] > first_max ? heap_bytes[i] : first_max;
        for (uint32_t i = samples - tenth; i < samples; i++)
            last_max = heap_bytes[i] > last_max ? heap_bytes[i] : last_max;
        kprintf("(heap in use %lu -> %lu KiB) ", (unsigned long)(first_max / 1024),
                (unsigned long)(last_max / 1024));
        KCHECK(last_max <= first_max + HEAP_SLACK);
    }

    for (int i = 0; i < WORKERS; i++) {
        kfree(workers[i]);
        workers[i] = NULL;
    }
    mem_settle_like(&before, 3000, &after);
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
}
