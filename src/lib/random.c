/*
 * random.c - random bytes for secrets. See random.h.
 */
#include "lib/random.h"
#include "lib/sha256.h"
#include "lib/string.h"
#include "arch/x86_64/cpu_info.h"
#include "drivers/timer.h"
#include "sync/spinlock.h"

#define EVENT_SLOTS 8

static struct spinlock random_lock = SPINLOCK_INIT("random");
static uint8_t  pool[SHA256_SIZE];
static uint64_t counter;
static uint64_t events[EVENT_SLOTS];        /* stirred without the lock */
static uint64_t event_count;

static inline uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static bool rdrand64(uint64_t *out)
{
    for (int i = 0; i < 10; i++) {
        uint8_t ok;
        __asm__ volatile ("rdrand %0; setc %1" : "=r"(*out), "=qm"(ok) :: "cc");
        if (ok)
            return true;
    }
    return false;
}

void random_note_event(uint64_t value)
{
    uint64_t n = __atomic_fetch_add(&event_count, 1, __ATOMIC_RELAXED);
    uint64_t mixed = value ^ (rdtsc() * 0x9E3779B97F4A7C15ull);
    __atomic_fetch_xor(&events[n % EVENT_SLOTS], mixed, __ATOMIC_RELAXED);
}

void random_bytes(void *out, size_t size)
{
    uint8_t *p = out;
    bool has_tsc = (cpu_info()->features & CPU_FEATURE_TSC) != 0;
    bool has_rdrand = (cpu_info()->features & CPU_FEATURE_RDRAND) != 0;
    uint64_t flags = spin_lock_irqsave(&random_lock);
    while (size > 0) {
        struct sha256 s;
        sha256_init(&s);
        sha256_update(&s, pool, sizeof pool);
        counter++;
        uint64_t stir[4 + EVENT_SLOTS];
        stir[0] = counter;
        stir[1] = has_tsc ? rdtsc() : 0;
        stir[2] = timer_ticks();
        stir[3] = 0;
        if (has_rdrand)
            rdrand64(&stir[3]);
        for (int i = 0; i < EVENT_SLOTS; i++)
            stir[4 + i] = __atomic_load_n(&events[i], __ATOMIC_RELAXED);
        sha256_update(&s, stir, sizeof stir);
        uint8_t block[SHA256_SIZE];
        sha256_final(&s, block);
        /* The next pool from this block (one-way), the output from it too
         * but under a different label, so one never reveals the other. */
        hmac_sha256(block, sizeof block, "pool", 4, pool);
        uint8_t piece[SHA256_SIZE];
        hmac_sha256(block, sizeof block, "out", 3, piece);
        size_t n = size < sizeof piece ? size : sizeof piece;
        memcpy(p, piece, n);
        p += n;
        size -= n;
        secure_zero(block, sizeof block);
        secure_zero(piece, sizeof piece);
        secure_zero(stir, sizeof stir);
    }
    spin_unlock_irqrestore(&random_lock, flags);
}
