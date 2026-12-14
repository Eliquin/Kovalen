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
 *         a stuck test;
 *       keyboard and mouse events (random_note_event), one bit per four.
 *   - READY once 256 bits have been credited. The CPU's source is
 *     credited at half its size (512 bits read count as 256) unless the
 *     boot option random.trust_cpu=off says not to count it at all;
 *     the jitter is collected at boot (up to 300 ms) only when that is
 *     not enough. On the Legion RDSEED makes it ready at once.
 *   - RESEEDED from the pool (and the CPU) every 60 s or 1 MiB, whichever
 *     is first, and as soon as it becomes ready.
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

/* At boot, once the timer runs (kernel.c): seed from the CPU, and from
 * the jitter if that is not enough. Logs where READY came from. */
void random_init(void);

void random_bytes(void *out, size_t size);
int  random_bytes_secure(void *out, size_t size, uint64_t timeout_ms);

/* Has 256 bits of entropy gone into the generator? */
bool random_ready(void);

/* Stir the pool (cheap; callable from interrupt handlers). */
void random_note_event(uint64_t value);

/* ---- for the tests -------------------------------------------------- */

struct random_stats {
    bool ready;
    uint32_t credited_bits;         /* credited since boot (capped)       */
    uint64_t reseeds;
    uint64_t cpu_words, cpu_failures;
    bool cpu_broken;                /* the repeated-value check tripped   */
    uint64_t jitter_runs, jitter_bits;  /* boot collections and their bits */
    uint64_t events;
};
void random_get_stats(struct random_stats *out);

/* The stuck test on three successive time deltas: true if the newest
 * one may carry entropy (not equal to the last, nor a constant step). */
bool random_jitter_sample_ok(uint64_t delta, uint64_t previous, uint64_t before);

/* A CPU source that returns `value` after `last`: true if it is to be
 * taken as broken (the same 64-bit value twice in a row). */
bool random_cpu_value_repeats(uint64_t value, uint64_t last);

#endif
