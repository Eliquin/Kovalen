/*
 * random.c - the kernel's random generator. See random.h for the design.
 *
 * Written from: RFC 8439 (ChaCha20); D. J. Bernstein, "Fast-key-erasure
 * random-number generators" (2017); Intel's DRNG guide (RDSEED/RDRAND:
 * retry on a clear carry flag, RDSEED for seeding); and how Linux's
 * random.c (read, not copied) handles a machine without a hardware
 * source (timing jitter, credited conservatively); NIST SP 800-90B for
 * the continuous health tests (entropy_health.c).
 */
#include "lib/random.h"
#include "lib/chacha20.h"
#include "lib/blake2b.h"
#include "lib/sha256.h"                 /* secure_zero */
#include "lib/string.h"
#include "lib/klog.h"
#include "lib/panic.h"
#include "lib/errno.h"
#include "arch/x86_64/cpu.h"                /* irq_save */
#include "arch/x86_64/cpu_info.h"
#include "boot/boot_info.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "test/ktest.h"                 /* ktest_is_running: the test hooks */

#define READY_BITS        256           /* credited before READY */
#define RESEED_MS         60000         /* reseed at least this often ... */
#define RESEED_BYTES      (1u << 20)    /* ... or after this much output */
#define CHUNK             4096          /* bytes per key, then a new key */
#define EVENT_SLOTS       8
#define KEYBOARD_BITS_PER_S 4           /* rate caps (entropy_health.h)    */
#define POINTER_BITS_PER_S  8
#define HEALTH_LOGS_MAX   8             /* failures logged per source      */
#define JITTER_PER_BIT    64
#define JITTER_BUDGET_MS  300
#define JITTER_MAX        (READY_BITS * JITTER_PER_BIT * 4)
#define RDSEED_TRIES      100
#define RDRAND_TRIES      10

static struct spinlock random_lock = SPINLOCK_INIT("random");

/* Under random_lock. */
static uint8_t key[CHACHA20_KEY_SIZE];
static struct blake2b pool;             /* what is waiting to be folded in */
static uint32_t pool_bits;              /* credited bits in it             */
static uint32_t credited_total;         /* since boot, capped              */
static uint64_t output_since_reseed;
static uint64_t reseeded_ms;
static uint64_t reseeds;
static uint64_t event_bits_credited;    /* whole bits of event credit used */
static bool trust_cpu = true;
static bool trust_jitter = true;        /* random.trust_jitter=off: mixed, not counted */
static bool initialised;
static bool warned_early;
/* Where the credit came from (whole bits, saturating), and the history
 * HWINFO_RANDOM shows. */
static uint32_t credited_cpu, credited_jitter, credited_input, credited_seed;
static uint64_t ready_ms;               /* uptime it became ready; 0: not  */
static uint64_t folds, last_fold_ms;    /* random_fold_now                 */
static bool     folded;                 /* last_fold_ms means something    */
static uint64_t seeds_mixed, seeds_counted;

/* Lock-free: from interrupt handlers. */
static uint64_t events[EVENT_SLOTS];
static uint64_t event_count;
static uint64_t event_eighths;          /* credit earned by events (atomic) */
static bool ready;                      /* atomic */

/* The event sources' judges (entropy_health.h), under events_lock: an
 * interrupt handler takes it, so always with interrupts off. Never held
 * with random_lock (events only add to event_eighths). */
static struct spinlock events_lock = SPINLOCK_INIT("random events");
static struct entropy_source sources[RANDOM_SOURCES] = {
    [RANDOM_SOURCE_KEYBOARD] = { .window_clean = true },     /* entropy_source_init */
    [RANDOM_SOURCE_POINTER]  = { .window_clean = true },
};
static struct entropy_limits limits[RANDOM_SOURCES] = {
    /* Until random_init knows the counter's rate: as if it ran at 3 GHz. */
    [RANDOM_SOURCE_KEYBOARD] = { 3000, 3000000000ull, KEYBOARD_BITS_PER_S },
    [RANDOM_SOURCE_POINTER]  = { 3000, 3000000000ull, POINTER_BITS_PER_S },
};
static uint32_t health_logs[RANDOM_SOURCES];

/* The CPU's source (under random_lock). */
static uint64_t cpu_last;
static bool cpu_broken;
static uint64_t cpu_words, cpu_failures, cpu_suspect;
static uint64_t jitter_runs, jitter_bits, jitter_unhealthy;

static const uint8_t zero_nonce[CHACHA20_NONCE_SIZE];

/* The tests' hooks (random.h, "for the tests"): only while the kernel
 * tests run; one atomic load otherwise. */
static random_cpu_test_source cpu_test_source;  /* atomic */
static bool fold_unlimited;                     /* atomic */
static bool broken_unlogged;                    /* under random_lock */

static inline uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static bool has(uint32_t feature)
{
    return (cpu_info()->features & feature) != 0;
}

/* ------------------------------------------------------ pure checks -- */

bool random_jitter_sample_ok(uint64_t delta, uint64_t previous, uint64_t before)
{
    /* Linux's jitterentropy and NIST SP 800-90B's repetition test say the
     * same thing: a delta equal to the last, or a constant step (the same
     * second difference), is a counter that is stuck or too coarse. */
    if (delta == 0 || delta == previous)
        return false;
    /* A delta equal to the one before last: a pattern of period two (120,
     * 124, 120, 124 ...) passes the step test - the steps alternate in
     * sign - and the health tests, yet carries nothing (the outside audit
     * of src/lib; a coarse or emulated TSC gives such patterns). */
    if (delta == before)
        return false;
    return delta - previous != previous - before;
}

bool random_cpu_value_repeats(uint64_t value, uint64_t last)
{
    return value == last;
}

bool random_cpu_value_suspect(uint64_t value)
{
    return value == 0 || value == UINT64_MAX;
}

const char *random_source_name(enum random_source source)
{
    switch (source) {
    case RANDOM_SOURCE_KEYBOARD: return "keyboard";
    case RANDOM_SOURCE_POINTER:  return "pointer";
    case RANDOM_SOURCES:         break;
    }
    return "?";
}

/* -------------------------------------------------- the CPU's source -- */

static bool rdseed64(uint64_t *out)
{
    for (int i = 0; i < RDSEED_TRIES; i++) {
        uint8_t ok;
        __asm__ volatile ("rdseed %0; setc %1" : "=r"(*out), "=qm"(ok) :: "cc");
        if (ok)
            return true;
        __asm__ volatile ("pause");     /* Intel: back off, then again */
    }
    return false;
}

static bool rdrand64(uint64_t *out)
{
    for (int i = 0; i < RDRAND_TRIES; i++) {
        uint8_t ok;
        __asm__ volatile ("rdrand %0; setc %1" : "=r"(*out), "=qm"(ok) :: "cc");
        if (ok)
            return true;
    }
    return false;
}

/* Up to `words` words from the CPU into the pool; how many came. Under
 * random_lock. A repeated value marks the source broken for good. */
static uint32_t cpu_into_pool_locked(uint32_t words)
{
    random_cpu_test_source scripted = __atomic_load_n(&cpu_test_source, __ATOMIC_ACQUIRE);
    if (scripted != NULL && !ktest_is_running())
        scripted = NULL;
    bool seed = scripted != NULL || has(CPU_FEATURE_RDSEED);
    bool rand = scripted == NULL && has(CPU_FEATURE_RDRAND);
    if (cpu_broken || (!seed && !rand))
        return 0;
    uint32_t got = 0;
    for (uint32_t i = 0; i < words; i++) {
        uint64_t v;
        bool read = scripted != NULL ? scripted(&v)
                  : (seed ? rdseed64(&v) : rdrand64(&v)) || (seed && rand && rdrand64(&v));
        if (!read) {
            cpu_failures++;
            continue;
        }
        if (cpu_words > 0 && random_cpu_value_repeats(v, cpu_last)) {
            cpu_broken = true;
            broken_unlogged = true;     /* said by the caller, outside the lock */
            break;
        }
        cpu_last = v;
        blake2b_update(&pool, &v, sizeof v);
        if (random_cpu_value_suspect(v)) {
            cpu_suspect++;              /* mixed in, not counted */
            continue;
        }
        cpu_words++;
        got++;
    }
    return got;
}

/* ----------------------------------------------------- timing jitter -- */

/* Samples of the TSC around a small data-dependent memory walk, into
 * `into` (the caller's own hash, folded into the pool under the lock);
 * returns the bits to credit, and in *refused how many samples the health
 * tests refused. Boot only: it takes up to JITTER_BUDGET_MS. */
static uint32_t jitter_collect(struct blake2b *into, uint32_t want_bits, uint64_t *refused)
{
    if (!has(CPU_FEATURE_TSC))
        return 0;
    static uint8_t walk[4096];
    static struct entropy_source health;    /* boot only, one caller */
    entropy_source_init(&health);
    uint64_t deltas[64], previous = 0, before = 0;
    uint32_t good = 0, filled = 0, index = 0;
    uint64_t deadline = timer_uptime_ms() + JITTER_BUDGET_MS;
    for (uint32_t n = 0; n < JITTER_MAX && good < want_bits * JITTER_PER_BIT; n++) {
        uint64_t t0 = rdtsc();
        for (int k = 0; k < 32; k++) {
            index = (index * 31 + (uint32_t)t0 + walk[index]) & (sizeof walk - 1);
            walk[index]++;
        }
        uint64_t delta = rdtsc() - t0;
        /* Every sample feeds the health tests (on its low byte, where
         * the jitter is); a sample counts only if it passes them, the
         * source is healthy, and it is not stuck. */
        bool healthy = entropy_health_feed(&health, (uint8_t)delta) && !health.unhealthy;
        if (!healthy)
            (*refused)++;
        else if (random_jitter_sample_ok(delta, previous, before))
            good++;
        before = previous;
        previous = delta;
        deltas[filled++] = delta;
        if (filled == 64) {
            blake2b_update(into, deltas, sizeof deltas);
            filled = 0;
            if (timer_uptime_ms() > deadline)
                break;
        }
    }
    blake2b_update(into, deltas, filled * sizeof deltas[0]);
    secure_zero(deltas, sizeof deltas);
    secure_zero(&health, sizeof health);
    return good / JITTER_PER_BIT;
}

/* ----------------------------------------------------- the generator -- */

static uint32_t add_capped(uint32_t a, uint32_t b)
{
    return a + b > UINT32_MAX / 2 || a + b < a ? UINT32_MAX / 2 : a + b;
}

/* `bits` credited, counted against where they came from (`from`). */
static void credit_locked(uint32_t bits, uint32_t *from)
{
    pool_bits = pool_bits + bits > READY_BITS * 4 ? READY_BITS * 4 : pool_bits + bits;
    credited_total = add_capped(credited_total, bits);
    *from = add_capped(*from, bits);
}

/* What the last fold saw (under random_lock): with no event noted since,
 * the slots hold what was folded already - folding them again would add
 * nothing, credit nothing, and cost every random_bytes a hash (K887). */
static uint64_t folded_event_count = UINT64_MAX, folded_event_eighths;
static uint64_t event_folds;            /* times the slow path ran */

/* The events since the last fold, into the pool and credited. */
static void events_into_pool_locked(void)
{
    uint64_t count = __atomic_load_n(&event_count, __ATOMIC_RELAXED);
    uint64_t eighths = __atomic_load_n(&event_eighths, __ATOMIC_RELAXED);
    /* The fast path. Both counts unchanged: no event began since (the
     * count goes up first, random_note_event), and none earned credit
     * (its eighths are added last). An event between its count and its
     * slot's xor is folded with the next event, never lost; until then
     * it was not credited either. */
    if (count == folded_event_count && eighths == folded_event_eighths)
        return;
    folded_event_count = count;
    folded_event_eighths = eighths;
    event_folds++;
    uint64_t slots[EVENT_SLOTS];
    for (int i = 0; i < EVENT_SLOTS; i++)
        slots[i] = __atomic_load_n(&events[i], __ATOMIC_RELAXED);
    blake2b_update(&pool, slots, sizeof slots);
    blake2b_update(&pool, &count, sizeof count);
    /* Credit only what the events EARNED (random_note_event), in whole
     * bits; the fraction waits for the next fold. */
    uint64_t earned = eighths / 8;
    uint64_t fresh = earned - event_bits_credited;
    event_bits_credited = earned;
    credit_locked((uint32_t)(fresh > READY_BITS ? READY_BITS : fresh), &credited_input);
    secure_zero(slots, sizeof slots);
}

/* The new key from the old one and the pool; the pool starts over. */
static void reseed_locked(void)
{
    uint64_t t = rdtsc();
    blake2b_update(&pool, &t, sizeof t);
    blake2b_update(&pool, key, sizeof key);
    uint8_t digest[BLAKE2B_SIZE];
    blake2b_final(&pool, digest);
    memcpy(key, digest, sizeof key);
    secure_zero(digest, sizeof digest);
    blake2b_init(&pool);
    reseeded_ms = timer_uptime_ms();
    /* READY from ONE reseed that folded READY_BITS credited bits - not
     * from credit added up over many small ones, each of which an attacker
     * who knew the state before could follow by guessing its few new bits
     * against the output given out between them (the "catastrophic
     * reseed"; the outside audit of src/lib). */
    if (!__atomic_load_n(&ready, __ATOMIC_RELAXED) && pool_bits >= READY_BITS) {
        ready_ms = reseeded_ms > 0 ? reseeded_ms : 1;
        __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
    }
    pool_bits = 0;
    output_since_reseed = 0;
    reseeds++;
}

/* Reseed if it is time, or if it would make the generator ready. */
static void maybe_reseed_locked(void)
{
    bool is_ready = __atomic_load_n(&ready, __ATOMIC_RELAXED);
    events_into_pool_locked();
    if (!is_ready) {
        if (pool_bits >= READY_BITS)
            reseed_locked();
        return;
    }
    if (output_since_reseed >= RESEED_BYTES || timer_uptime_ms() - reseeded_ms >= RESEED_MS) {
        uint32_t got = cpu_into_pool_locked(4);
        if (trust_cpu)
            credit_locked(got * 64, &credited_cpu);
        reseed_locked();
    }
}

/* Up to CHUNK bytes with the current key, and the next key (fast key
 * erasure): block 0's first half is the next key, the rest is output. */
static void generate_locked(uint8_t *out, size_t size)
{
    uint8_t block[CHACHA20_BLOCK_SIZE];
    uint8_t next[CHACHA20_KEY_SIZE];
    chacha20_block(key, 0, zero_nonce, block);
    memcpy(next, block, sizeof next);
    size_t n = size < sizeof block - sizeof next ? size : sizeof block - sizeof next;
    memcpy(out, block + sizeof next, n);
    size_t done = n;
    for (uint32_t counter = 1; done < size; counter++) {
        chacha20_block(key, counter, zero_nonce, block);
        n = size - done < sizeof block ? size - done : sizeof block;
        memcpy(out + done, block, n);
        done += n;
    }
    memcpy(key, next, sizeof key);
    secure_zero(block, sizeof block);
    secure_zero(next, sizeof next);
    output_since_reseed += size;
}

/* random_lock held: did the CPU's source just turn out broken (to be said
 * once the lock is let go)? */
static bool take_broken_news_locked(void)
{
    bool news = broken_unlogged;
    broken_unlogged = false;
    return news;
}

static void say_broken(void)
{
    klog_fail("Random: the CPU's generator returned the same value twice in a row - "
              "taken as broken, never used again");
}

/* Before random_init (nothing in the kernel should): the CPU, if it has a
 * source, so the bytes are at least not constant. */
static void initialise_locked(void)
{
    if (initialised)
        return;
    blake2b_init(&pool);
    cpu_into_pool_locked(4);
    initialised = true;
    reseed_locked();
}

/* random_bytes; `warn`: say so the first time it is before READY. */
static void bytes(void *out, size_t size, bool warn, void *caller)
{
    uint8_t *p = out;
    uint64_t flags = spin_lock_irqsave(&random_lock);
    initialise_locked();
    maybe_reseed_locked();
    bool early = warn && !__atomic_load_n(&ready, __ATOMIC_RELAXED) && !warned_early;
    if (early)
        warned_early = true;
    bool broken_news = take_broken_news_locked();
    while (size > 0) {
        size_t n = size < CHUNK ? size : CHUNK;
        generate_locked(p, n);
        p += n;
        size -= n;
    }
    spin_unlock_irqrestore(&random_lock, flags);
    if (broken_news)
        say_broken();
    if (early)
        klog_warn("Random: bytes asked for before the generator was seeded (from %p); "
                  "they are the best there is so far", caller);
}

void random_bytes(void *out, size_t size)
{
    bytes(out, size, true, __builtin_return_address(0));
}

void random_bytes_for_seed(void *out, size_t size)
{
    bytes(out, size, false, NULL);
}

void random_settle(void)
{
    if (random_ready())
        return;
    uint64_t flags = spin_lock_irqsave(&random_lock);
    if (initialised)
        maybe_reseed_locked();          /* folds the events; reseeds if READY now */
    spin_unlock_irqrestore(&random_lock, flags);
}

int random_fold_now(void)
{
    uint64_t now = timer_uptime_ms();
    bool unlimited = __atomic_load_n(&fold_unlimited, __ATOMIC_ACQUIRE) && ktest_is_running();
    uint64_t flags = spin_lock_irqsave(&random_lock);
    if (!unlimited && folded && now - last_fold_ms < RANDOM_FOLD_MIN_MS) {
        spin_unlock_irqrestore(&random_lock, flags);
        return -EAGAIN;
    }
    initialise_locked();
    /* Everything the pool has: the events (earned credit with them), the
     * CPU's words as at a periodic reseed, then the new key. */
    events_into_pool_locked();
    uint32_t got = cpu_into_pool_locked(4);
    if (trust_cpu)
        credit_locked(got * 64, &credited_cpu);
    /* Not ready yet: a new key only from a pool that holds enough (see
     * reseed_locked). Folding sooner would also empty the pool, so a fold
     * every second could keep the generator from ever being ready. */
    bool keyed = random_ready() || pool_bits >= READY_BITS;
    if (keyed)
        reseed_locked();
    folds++;
    last_fold_ms = now;
    folded = true;
    uint64_t n = folds;
    bool now_ready = random_ready();
    bool broken_news = take_broken_news_locked();
    spin_unlock_irqrestore(&random_lock, flags);
    if (broken_news)
        say_broken();
    if (!unlimited)                     /* (the stress test folds thousands of times) */
        klog_info(keyed ? "Random: a new key was made from the pool at the person's request "
                          "(fold %lu)%s"
                        : "Random: the pool keeps gathering - not enough in it for a new key yet "
                          "(fold %lu)%s", n, now_ready ? "" : "; still not ready");
    return 0;
}

/* ------------------------------------------------------- test hooks -- */

random_cpu_test_source random_set_cpu_test_source(random_cpu_test_source source)
{
    KASSERT(source == NULL || ktest_is_running());
    return __atomic_exchange_n(&cpu_test_source, source, __ATOMIC_ACQ_REL);
}

void random_test_fold_unlimited(bool on)
{
    KASSERT(!on || ktest_is_running());
    __atomic_store_n(&fold_unlimited, on, __ATOMIC_RELEASE);
}

void random_test_unready(struct random_test_saved *saved)
{
    KASSERT(ktest_is_running());
    uint64_t flags = spin_lock_irqsave(&random_lock);
    saved->ready = __atomic_load_n(&ready, __ATOMIC_RELAXED);
    saved->credited_total = credited_total;
    saved->cpu_broken = cpu_broken;
    saved->cpu_last = cpu_last;
    saved->cpu_words = cpu_words;
    saved->credited_cpu = credited_cpu;
    __atomic_store_n(&ready, false, __ATOMIC_RELEASE);
    credited_total = 0;
    pool_bits = 0;
    cpu_broken = false;
    cpu_words = 0;                      /* (the repeat check starts afresh) */
    spin_unlock_irqrestore(&random_lock, flags);
}

void random_test_sources(struct entropy_source saved[RANDOM_SOURCES], bool restore)
{
    KASSERT(ktest_is_running());
    uint64_t flags = spin_lock_irqsave(&events_lock);
    for (int i = 0; i < RANDOM_SOURCES; i++) {
        if (restore)
            sources[i] = saved[i];
        else
            saved[i] = sources[i];
    }
    spin_unlock_irqrestore(&events_lock, flags);
}

void random_test_restore(const struct random_test_saved *saved)
{
    KASSERT(ktest_is_running());
    random_set_cpu_test_source(NULL);
    uint64_t flags = spin_lock_irqsave(&random_lock);
    credited_total = saved->credited_total > credited_total ? saved->credited_total
                                                            : credited_total;
    cpu_broken = saved->cpu_broken;
    cpu_last = saved->cpu_last;
    cpu_words += saved->cpu_words;
    credited_cpu = saved->credited_cpu;     /* the scripted words were no CPU's */
    broken_unlogged = false;
    reseed_locked();                    /* the key as a ready generator's again */
    if (saved->ready)
        __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&random_lock, flags);
}

void random_add_seed(const void *seed, size_t size, bool count)
{
    /* Under its own name in the pool, so the same bytes mixed in for
     * another reason never cancel or stand in for it. */
    static const char domain[] = "Kovalen saved seed";
    uint64_t flags = spin_lock_irqsave(&random_lock);
    initialise_locked();
    blake2b_update(&pool, domain, sizeof domain);
    blake2b_update(&pool, seed, size);
    seeds_mixed++;
    if (count) {
        credit_locked((uint32_t)(size * 8 / 2 > READY_BITS ? READY_BITS : size * 8 / 2),
                      &credited_seed);
        seeds_counted++;
    }
    events_into_pool_locked();
    /* In the key now, not at the next reseed - once the generator is
     * ready, or this pool is enough to make it so (reseed_locked). */
    if (random_ready() || pool_bits >= READY_BITS)
        reseed_locked();
    spin_unlock_irqrestore(&random_lock, flags);
}

bool random_ready(void)
{
    return __atomic_load_n(&ready, __ATOMIC_ACQUIRE);
}

int random_bytes_secure(void *out, size_t size, uint64_t timeout_ms)
{
    uint64_t deadline = timer_uptime_ms() + timeout_ms;
    while (!random_ready()) {
        /* Events may have made enough meanwhile: fold them in. */
        uint64_t flags = spin_lock_irqsave(&random_lock);
        if (initialised)
            maybe_reseed_locked();
        spin_unlock_irqrestore(&random_lock, flags);
        if (random_ready())
            break;
        if (timer_uptime_ms() >= deadline)
            return -EAGAIN;
        thread_sleep_ms(10);
    }
    random_bytes(out, size);
    return 0;
}

int random_wait_ready(void)
{
    sched_assert_may_block();
    for (;;) {
        random_settle();                /* events may have made it ready */
        if (random_ready())
            return 0;
        uint64_t flags = irq_save();
        int result = wait_queue_wait_interruptible(NULL, NULL,
                                                   timer_deadline_ms(RANDOM_WAIT_POLL_MS));
        irq_restore(flags);
        if (result == -EINTR)
            return -EINTR;
    }
}

void random_note_event(enum random_source source, uint64_t value)
{
    uint64_t now = rdtsc();
    uint64_t n = __atomic_fetch_add(&event_count, 1, __ATOMIC_RELAXED);
    uint64_t mixed = value ^ (now * 0x9E3779B97F4A7C15ull);
    __atomic_fetch_xor(&events[n % EVENT_SLOTS], mixed, __ATOMIC_RELAXED);
    if ((unsigned)source >= RANDOM_SOURCES)
        return;                         /* mixed in; a caller's bug earns nothing */

    /* The credit: judged per source (entropy_health.h). */
    uint64_t flags = spin_lock_irqsave(&events_lock);
    struct entropy_source *s = &sources[source];
    uint64_t failures_before = s->rct_failures + s->apt_failures;
    uint32_t eighths = entropy_sample(s, &limits[source], now, value, NULL);
    bool failed = s->rct_failures + s->apt_failures != failures_before;
    bool log = failed && health_logs[source] < HEALTH_LOGS_MAX;
    uint32_t logged = log ? ++health_logs[source] : 0;
    uint64_t rct = s->rct_failures, apt = s->apt_failures;
    spin_unlock_irqrestore(&events_lock, flags);
    if (eighths > 0)
        __atomic_fetch_add(&event_eighths, eighths, __ATOMIC_RELAXED);
    if (log)
        klog_warn("Random: the %s's timing failed a health test (repetition %lu, "
                  "proportion %lu): its events earn no entropy until a clean window "
                  "has passed%s", random_source_name(source), rct, apt,
                  logged == HEALTH_LOGS_MAX ? "; further failures are counted, not logged" : "");
}

void random_init(void)
{
    trust_cpu = !boot_cmdline_has("random.trust_cpu=off");
    trust_jitter = !boot_cmdline_has("random.trust_jitter=off");
    /* The event judges' limits from the counter's real rate: a regular
     * gap is one under a microsecond; the rate cap counts real seconds. */
    uint64_t hz = timer_tsc_hz();
    if (hz >= 1000000ull) {
        uint64_t f = spin_lock_irqsave(&events_lock);
        for (int i = 0; i < RANDOM_SOURCES; i++) {
            limits[i].min_gap = hz / 1000000ull;
            limits[i].ticks_per_s = hz;
        }
        spin_unlock_irqrestore(&events_lock, f);
    }
    uint64_t flags = spin_lock_irqsave(&random_lock);
    if (!initialised) {
        blake2b_init(&pool);
        initialised = true;
    }
    uint32_t words = cpu_into_pool_locked(READY_BITS / 64 * 2);    /* 512 bits */
    if (trust_cpu)
        credit_locked(words * 64 / 2, &credited_cpu);             /* half, to be safe */
    spin_unlock_irqrestore(&random_lock, flags);

    /* Not enough from the CPU (none, broken, or not trusted): the jitter,
     * into a hash of its own outside the lock (it takes up to
     * JITTER_BUDGET_MS), then folded into the pool under it. */
    const char *source = trust_cpu && words > 0 ? (has(CPU_FEATURE_RDSEED) ? "RDSEED" : "RDRAND")
                                                : NULL;
    flags = spin_lock_irqsave(&random_lock);
    bool short_of_bits = pool_bits < READY_BITS;
    spin_unlock_irqrestore(&random_lock, flags);
    uint32_t jitter = 0;
    uint64_t jitter_ms = 0, refused = 0;
    uint8_t digest[BLAKE2B_SIZE];
    if (short_of_bits) {
        struct blake2b mine;
        blake2b_init(&mine);
        uint64_t t0 = timer_uptime_ms();
        jitter = jitter_collect(&mine, READY_BITS, &refused);
        jitter_ms = timer_uptime_ms() - t0;
        blake2b_final(&mine, digest);
        secure_zero(&mine, sizeof mine);
    }
    flags = spin_lock_irqsave(&random_lock);
    if (short_of_bits) {
        blake2b_update(&pool, digest, sizeof digest);
        jitter_runs++;
        jitter_bits += jitter;
        jitter_unhealthy += refused;
        if (trust_jitter)
            credit_locked(jitter, &credited_jitter);
    }
    secure_zero(digest, sizeof digest);
    /* A key from this pool only if it is enough (reseed_locked); short of
     * it, its CPU words and jitter stay in it, credit and all, for the
     * input to top up (the fresh review of audit 5: an unconditional
     * reseed here threw a short boot's credit away). */
    if (pool_bits >= READY_BITS)
        reseed_locked();
    bool now_ready = random_ready();
    bool broken = cpu_broken;
    broken_unlogged = false;            /* (said just below) */
    uint32_t bits = now_ready ? credited_total : pool_bits;
    spin_unlock_irqrestore(&random_lock, flags);

    if (broken)
        klog_fail("Random: the CPU's generator returned the same value twice in a row - "
                  "taken as broken, never used again");
    if (short_of_bits)
        klog_detail("Random: timing jitter for %lu ms: %u bits%s", jitter_ms, jitter,
                    refused > 0 ? " (some samples failed the health tests)" : "");
    bool jitter_counted = jitter > 0 && trust_jitter;
    if (now_ready)
        klog_ok("Random: ready, %u bits of entropy from %s%s%s", bits,
                source != NULL ? source : "",
                source != NULL && jitter_counted ? " and " : "",
                jitter_counted ? "timing jitter" : "");
    else
        klog_warn("Random: not ready yet (%u of %d bits): keys and SOCKET_RANDOM wait for "
                  "keyboard or mouse input", bits, READY_BITS);
    if (!trust_cpu)
        klog_detail("Random: random.trust_cpu=off - the CPU's generator is mixed in, not "
                    "counted");
    if (!trust_jitter)
        klog_detail("Random: random.trust_jitter=off - the boot's timing jitter is mixed in, "
                    "not counted");
}

void random_get_stats(struct random_stats *out)
{
    uint64_t flags = spin_lock_irqsave(&random_lock);
    out->ready = random_ready();
    out->credited_bits = credited_total;
    out->pool_bits = pool_bits;
    out->reseeds = reseeds;
    out->cpu_words = cpu_words;
    out->cpu_failures = cpu_failures;
    out->cpu_broken = cpu_broken;
    out->jitter_runs = jitter_runs;
    out->jitter_bits = jitter_bits;
    out->events = __atomic_load_n(&event_count, __ATOMIC_RELAXED);
    out->event_folds = event_folds;
    out->cpu_suspect = cpu_suspect;
    out->jitter_unhealthy = jitter_unhealthy;
    out->trust_cpu = trust_cpu;
    out->trust_jitter = trust_jitter;
    out->cpu_bits = credited_cpu;
    out->jitter_bits_credited = credited_jitter;
    out->input_bits = credited_input;
    out->seed_bits = credited_seed;
    uint64_t earned = __atomic_load_n(&event_eighths, __ATOMIC_RELAXED) / 8;
    uint64_t pending = earned - event_bits_credited;
    out->pending_input_bits = (uint32_t)(pending > READY_BITS ? READY_BITS : pending);
    out->ready_ms = ready_ms;
    out->folds = folds;
    out->last_fold_ms = folded ? last_fold_ms : 0;
    out->seeds_mixed = seeds_mixed;
    out->seeds_counted = seeds_counted;
    spin_unlock_irqrestore(&random_lock, flags);
    flags = spin_lock_irqsave(&events_lock);
    for (int i = 0; i < RANDOM_SOURCES; i++) {
        const struct entropy_source *s = &sources[i];
        struct random_source_stats *o = &out->sources[i];
        o->samples = s->samples;
        o->credited_eighths = s->credited_eighths;
        for (int v = 0; v < ENTROPY_VERDICTS; v++)
            o->verdicts[v] = s->verdicts[v];
        o->rct_failures = s->rct_failures;
        o->apt_failures = s->apt_failures;
        o->unhealthy = s->unhealthy;
        o->cap_bits_per_s = limits[i].max_bits_per_s;
    }
    spin_unlock_irqrestore(&events_lock, flags);
}
