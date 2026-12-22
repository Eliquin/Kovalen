/*
 * mm/memtest.c - see memtest.h.
 */
#include "mm/memtest.h"
#include "mm/pmm.h"
#include "mm/memory.h"
#include "mm/kheap.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "lib/errno.h"

#define CHUNK_PAGES   512u               /* 2 MiB                          */
#define SMALL_PAGES   16u                /* 64 KiB, when 2 MiB runs are gone */
#define MAX_CHUNKS    65536u             /* 128 GiB in 2 MiB blocks        */
#define MIB_PAGES     256u

static const char *const names[MEMTEST_PATTERNS] = {
    "own address", "checkerboard", "checkerboard inverted", "walking ones", "random",
};

const char *memtest_pattern_name(enum memtest_pattern pattern)
{
    return (unsigned)pattern < MEMTEST_PATTERNS ? names[pattern] : "?";
}

uint64_t memtest_mix(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

uint64_t memtest_value(enum memtest_pattern pattern, uint64_t phys, uint64_t seed)
{
    switch (pattern) {
    case MEMTEST_OWN_ADDRESS:      return phys;
    case MEMTEST_CHECKER:          return (phys >> 3) & 1 ? 0xAAAAAAAAAAAAAAAAull
                                                          : 0x5555555555555555ull;
    case MEMTEST_CHECKER_INVERTED: return (phys >> 3) & 1 ? 0x5555555555555555ull
                                                          : 0xAAAAAAAAAAAAAAAAull;
    case MEMTEST_WALKING_ONES:     return 1ull << ((phys >> 3) & 63);
    case MEMTEST_RANDOM:           return memtest_mix(phys ^ seed);
    default:                       return 0;
    }
}

void memtest_fill(uint64_t *p, size_t bytes, uint64_t phys,
                  enum memtest_pattern pattern, uint64_t seed)
{
    volatile uint64_t *w = p;
    for (size_t i = 0; i < bytes / 8; i++)
        w[i] = memtest_value(pattern, phys + i * 8, seed);
}

uint64_t memtest_check(const uint64_t *p, size_t bytes, uint64_t phys,
                       enum memtest_pattern pattern, uint64_t seed,
                       uint64_t *bad_phys, uint64_t *expected, uint64_t *actual)
{
    const volatile uint64_t *w = p;
    uint64_t wrong = 0;
    for (size_t i = 0; i < bytes / 8; i++) {
        uint64_t want = memtest_value(pattern, phys + i * 8, seed);
        uint64_t got = w[i];
        if (got != want) {
            if (wrong == 0) {
                *bad_phys = phys + i * 8;
                *expected = want;
                *actual = got;
            }
            wrong++;
        }
    }
    return wrong;
}

struct chunk {
    phys_addr_t phys;
    uint32_t    pages;
};

int memtest_step(struct stats_memtest *io, bool (*stop)(void))
{
    if (io->pattern >= MEMTEST_PATTERNS || io->reserved != 0)
        return -EINVAL;
    uint64_t want_mib = io->mib;
    enum memtest_pattern pattern = (enum memtest_pattern)io->pattern;
    uint64_t seed = io->seed;
    memset(&io->tested_mib, 0, sizeof *io - offsetof(struct stats_memtest, tested_mib));

    /* What it may take: the free RAM less a reserve for everything else
     * (an eighth of the RAM, at least 64 MiB). */
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    uint64_t reserve = stats.total_pages / 8 > 64u * MIB_PAGES ? stats.total_pages / 8
                                                                : 64u * MIB_PAGES;
    uint64_t spare = stats.free_pages > reserve ? stats.free_pages - reserve : 0;
    io->spare_mib = spare / MIB_PAGES;
    io->free_mib = stats.free_pages / MIB_PAGES;
    io->kept_mib = reserve / MIB_PAGES;
    uint64_t target = want_mib != 0 && want_mib <= spare / MIB_PAGES ? want_mib * MIB_PAGES
                                                                     : spare;
    if (target < SMALL_PAGES)
        return -ENOMEM;

    struct chunk *chunks = kmalloc(sizeof *chunks * MAX_CHUNKS);
    if (chunks == NULL)
        return -ENOMEM;
    uint32_t used = 0;
    uint64_t taken = 0;
    while (taken < target && used < MAX_CHUNKS) {
        uint32_t pages = target - taken >= CHUNK_PAGES ? CHUNK_PAGES : SMALL_PAGES;
        phys_addr_t at = pmm_alloc_pages(pages);
        if (at == PHYS_NULL && pages == CHUNK_PAGES) {
            pages = SMALL_PAGES;
            at = pmm_alloc_pages(pages);
        }
        if (at == PHYS_NULL)
            break;
        chunks[used].phys = at;
        chunks[used].pages = pages;
        used++;
        taken += pages;
    }
    io->tested_mib = taken / MIB_PAGES;

    uint64_t started = timer_uptime_ms();
    bool stopped = false;
    /* Every block written first, then every block read: see memtest.h. */
    for (uint32_t i = 0; i < used && !stopped; i++) {
        memtest_fill(phys_to_virt(chunks[i].phys), chunks[i].pages * 4096ull,
                     chunks[i].phys, pattern, seed);
        if ((i & 15) == 15) {
            thread_yield();
            stopped = stop != NULL && stop();
        }
    }
    for (uint32_t i = 0; i < used && !stopped; i++) {
        uint64_t bad = 0, expected = 0, actual = 0;
        uint64_t n = memtest_check(phys_to_virt(chunks[i].phys), chunks[i].pages * 4096ull,
                                   chunks[i].phys, pattern, seed, &bad, &expected, &actual);
        if (n != 0) {
            if (io->bad_count < STATS_MEMTEST_BAD_MAX) {
                struct stats_memtest_bad *b = &io->bad[io->bad_count++];
                b->phys = bad;
                b->expected = expected;
                b->actual = actual;
                b->more = n - 1;
            }
            io->wrong += n;
        }
        if ((i & 15) == 15) {
            thread_yield();
            stopped = stop != NULL && stop();
        }
    }
    for (uint32_t i = 0; i < used; i++)
        pmm_free_pages(chunks[i].phys, chunks[i].pages);
    kfree(chunks);
    io->ms = timer_uptime_ms() - started;
    return stopped ? -EINTR : 0;
}
