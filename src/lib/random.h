/*
 * random.h - the kernel's random generator: keys, salts, nonces, the
 * programs' SOCKET_RANDOM, and the less secret uses (ASLR, IDs).
 *
 * HOW IT WORKS (random.c; G4 - an outside review found the old one had
 * no seed it could vouch for)
 *   - A ChaCha20 generator (RFC 8439's block function) with "fast key
 *     erasure": every request makes its output and the generator's next
 *     key from the current key, then forgets the old one - what is read
 *     from memory later says nothing about bytes handed out before.
 *   - Its key comes from an entropy POOL (BLAKE2b) fed by:
 *       the CPU: RDSEED, else RDRAND, the carry flag checked, retries
 *         limited, and a value repeated back to back taken as a broken
 *         source (then never used again);
 *       timing jitter: the time-stamp counter around a small memory
 *         walk, many thousands of times (as Linux does on a machine with
 *         nothing better), credited at one bit per 64 samples that pass
 *         a stuck test and the same continuous health tests as events;
 *       keyboard and mouse events (random_note_event): every event is
 *         mixed in, but credit is EARNED (lib/entropy_health.h): a
 *         quarter of a bit for an event that is not a repeat, whose
 *         timing is neither stuck nor regular, from a source that passes
 *         NIST SP 800-90B's continuous health tests, within a per-source
 *         rate cap (keyboard 4 bits/s, pointer 8 bits/s). A held key, a
 *         steady slide or a device sending on a timer earns nothing.
 *   - READY once 256 bits have been credited. The CPU's source is
 *     credited at half its size (512 bits read count as 256) unless the
 *     boot option random.trust_cpu=off says not to count it at all;
 *     the jitter is collected at boot (up to 300 ms) only when that is
 *     not enough, and counted unless random.trust_jitter=off says not to
 *     (a virtual machine's timing may be the host's to choose; then the
 *     person's input, or a saved seed, makes it ready). On the Legion
 *     RDSEED makes it ready at once.
 *   - RESEEDED from the pool (and the CPU) every 60 s or 1 MiB, whichever
 *     is first, and as soon as it becomes ready.
 *   - A SAVED SEED (security/random_seed.h): 64 bytes from the generator
 *     kept on the system volume, read at the next start and mixed in;
 *     counted (256 bits) only when it is known to be fresh.
 *   - THE PERSON'S OWN INPUT, FOLDED IN AT ONCE (random_fold_now; Settings >
 *     Security, "Add my randomness"): a reseed on request, so what a
 *     person just typed and moved becomes the key now rather than at the
 *     next 60 s reseed. At most once a second (RANDOM_FOLD_MIN_MS).
 *
 * TWO WAYS TO ASK
 *   random_bytes         never waits and never fails: for uses that can't
 *                        wait (early ASLR, IDs, TCP's secrets at boot).
 *                        Before READY the bytes are the best there is,
 *                        and the first such use is logged.
 *   random_bytes_secure  for keys, salts and SOCKET_RANDOM: waits for
 *                        READY up to `timeout_ms`, then -EAGAIN (nothing
 *                        written). May sleep: not in interrupt handlers.
 */
#ifndef LIB_RANDOM_H
#define LIB_RANDOM_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "lib/entropy_health.h"

/* At boot, once the timer runs (kernel.c): seed from the CPU, and from
 * the jitter if that is not enough. Logs where READY came from. */
void random_init(void);

void random_bytes(void *out, size_t size);
int  random_bytes_secure(void *out, size_t size, uint64_t timeout_ms);

/* Has 256 bits of entropy gone into the generator? */
bool random_ready(void);

/* Wait, for as long as it takes, until the generator is READY: 0, or
 * -EINTR when the thread is asked to stop or a signal arrives for it
 * (an interruptible wait: a program blocked here can still be killed).
 * For the random devices (fs/devfs.c, K649), which wait for the seed as
 * getrandom does. Polls every RANDOM_WAIT_POLL_MS, folding in the events
 * earned meanwhile, as random_bytes_secure does. May sleep. */
#define RANDOM_WAIT_POLL_MS 10
int  random_wait_ready(void);

/* Fold the pool - with every event mixed in so far - into a new key now
 * (a reseed), as the person asked (SECURITY_RANDOM_FOLD). 0, or -EAGAIN
 * within RANDOM_FOLD_MIN_MS of the last one: folding again and again
 * with a little input each time is what lets someone who once learnt
 * the state keep up with it ("catastrophic reseeding"), so a person's
 * fold is limited like the periodic one is spaced. May sleep: no. */
#define RANDOM_FOLD_MIN_MS 1000
int  random_fold_now(void);

/* A saved seed (security/random_seed.c): mixed into the pool and folded
 * in at once; `count`: credited at half its size (64 bytes: 256 bits,
 * enough for READY), as the CPU's source is. */
void random_add_seed(const void *seed, size_t size, bool count);

/* Bytes for the next saved seed: random_bytes without its "asked for
 * before the generator was seeded" warning - the seed file says itself
 * whether the generator was ready (RANDOM_SEED_FLAG_READY). */
void random_bytes_for_seed(void *out, size_t size);

/* Not ready yet: fold in the events earned so far, and become ready if
 * they made it (nothing else does while nobody asks for bytes; the login
 * screen's progress bar reads the answer). Cheap; any thread. */
void random_settle(void);

/* Where an event came from: each source has its own timing history,
 * health tests and rate cap, so one can't vouch for another. */
enum random_source {
    RANDOM_SOURCE_KEYBOARD = 0,
    RANDOM_SOURCE_POINTER,
    RANDOM_SOURCES
};

/* An input event: mixed into the pool always, credited only if it earns
 * it (above). Cheap (a counter read and a short lock); callable from
 * interrupt handlers. `value` says what happened (a key and its state, a
 * movement): the same value twice in a row earns nothing. */
void random_note_event(enum random_source source, uint64_t value);

/* ---- for the tests -------------------------------------------------- */

/* The kernel tests only (KASSERTed; ignored outside a test run, like
 * dma_set_test_hook): a scripted CPU source in place of RDSEED/RDRAND -
 * true and a word, or false for a failed read (NULL: the real one again;
 * returns the one before). */
typedef bool (*random_cpu_test_source)(uint64_t *out);
random_cpu_test_source random_set_cpu_test_source(random_cpu_test_source source);
/* random_fold_now without its once-a-second limit (and its log line), for
 * the concurrency stress. */
void random_test_fold_unlimited(bool on);
/* Make the generator NOT READY with nothing credited and a CPU source not
 * (yet) broken, saving what it was; random_test_restore puts it back (the
 * real CPU source too) and reseeds, so later tests find it ready. */
struct random_test_saved {
    bool ready, cpu_broken;
    uint32_t credited_total;
    uint32_t credited_cpu;
    uint64_t cpu_last, cpu_words;
};
/* The input sources' judges, saved (restore false) and put back: a test
 * flooding them (which rightly fails their health tests) leaves them as
 * they were for the next. */
void random_test_sources(struct entropy_source saved[RANDOM_SOURCES], bool restore);
void random_test_unready(struct random_test_saved *saved);
void random_test_restore(const struct random_test_saved *saved);

struct random_stats {
    bool ready;
    bool trust_cpu;                 /* random.trust_cpu=off not given      */
    bool trust_jitter;              /* random.trust_jitter=off not given   */
    uint32_t credited_bits;         /* credited since boot (capped)       */
    /* What READY came from: bits credited from each (whole bits). */
    uint32_t cpu_bits, jitter_bits_credited, input_bits, seed_bits;
    uint32_t pending_input_bits;    /* earned by events, not folded in yet */
    uint32_t pool_bits;             /* credited in the pool now: READY comes
                                     * from one reseed of READY_BITS here  */
    uint64_t ready_ms;              /* uptime it became ready; 0: not yet  */
    uint64_t folds, last_fold_ms;   /* random_fold_now's                   */
    uint64_t seeds_mixed, seeds_counted;
    uint64_t reseeds;
    uint64_t cpu_words, cpu_failures;
    bool cpu_broken;                /* the repeated-value check tripped   */
    uint64_t jitter_runs, jitter_bits;  /* boot collections and their bits */
    uint64_t events;
    uint64_t event_folds;           /* times new events were hashed into the
                                     * pool (none new: skipped, K887)     */
    uint64_t cpu_suspect;           /* words of all zeros or all ones      */
    uint64_t jitter_unhealthy;      /* boot jitter samples refused by the
                                     * health tests                        */
    struct random_source_stats {
        uint64_t samples, credited_eighths;
        uint64_t verdicts[ENTROPY_VERDICTS];
        uint64_t rct_failures, apt_failures;
        bool unhealthy;
        uint32_t cap_bits_per_s;    /* its rate cap                       */
    } sources[RANDOM_SOURCES];
};
void random_get_stats(struct random_stats *out);

/* The stuck test on three successive time deltas: true if the newest
 * one may carry entropy (not equal to the last, nor a constant step). */
bool random_jitter_sample_ok(uint64_t delta, uint64_t previous, uint64_t before);

/* A CPU source that returns `value` after `last`: true if it is to be
 * taken as broken (the same 64-bit value twice in a row). */
bool random_cpu_value_repeats(uint64_t value, uint64_t last);

/* A CPU word not to be counted: all zeros or all ones, what a failing
 * RDRAND gives with the carry flag still set (an AMD erratum returned
 * all ones after a resume). Mixed in, never credited. */
bool random_cpu_value_suspect(uint64_t value);

/* "keyboard", "pointer". */
const char *random_source_name(enum random_source source);

#endif
