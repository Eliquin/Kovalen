/*
 * memtest_cmds.c - `memtest [MB] [PASSES]`: the free RAM, written and
 * read back (memtest_cmds.h).
 *
 * Each pattern is written into ALL the pages taken before any is read
 * back: far more than the processor's caches hold, so the reads come
 * from the RAM itself, not from a cache that still has what was written.
 */
#include "shell/memtest_cmds.h"
#include "shell/common.h"
#include "shell/users.h"
#include "mm/pmm.h"
#include "mm/memory.h"
#include "mm/kheap.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "lib/errno.h"

#define CHUNK_PAGES   512u               /* 2 MiB                          */
#define SMALL_PAGES   16u                /* 64 KiB, when 2 MiB runs are gone */
#define MAX_CHUNKS    65536u
#define MAX_SHOWN     20u                /* bad words printed one by one   */
#define MIB_PAGES     256u

/* ------------------------------------------------------------ command -- */

struct chunk {
    phys_addr_t phys;
    uint32_t    pages;
};

static bool parse_number(const char *word, uint64_t *out)
{
    uint64_t n = 0;
    if (*word == '\0')
        return false;
    for (; *word != '\0'; word++) {
        if (*word < '0' || *word > '9' || n > 100000000ull)
            return false;
        n = n * 10 + (uint64_t)(*word - '0');
    }
    *out = n;
    return true;
}

static void give_back(struct chunk *chunks, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
        pmm_free_pages(chunks[i].phys, chunks[i].pages);
}

int64_t memtest_run(const char *args)
{
    if (!shell_is_root()) {
        kprintf("memtest: only root tests the memory ('sudo memtest')\n");
        return -EPERM;
    }
    char line[SHELL_LINE_MAX];
    strlcpy(line, args != NULL ? args : "", sizeof line);
    const char *words[3];
    int count = shell_split(line, words, 3);
    uint64_t want_mib = 0, passes = 1;
    if (count < 0 || count > 2 || (count >= 1 && (!parse_number(words[0], &want_mib) ||
                                                  want_mib == 0)) ||
        (count == 2 && (!parse_number(words[1], &passes) || passes == 0 || passes > 100))) {
        kprintf("Usage: memtest [MB] [PASSES]   test MB of the free RAM (all it can spare\n"
                "                               if left out), PASSES times (1-100, 1)\n");
        return -EINVAL;
    }

    /* What it may take: the free RAM less a reserve for everything else
     * (an eighth of the RAM, at least 64 MiB). */
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    uint64_t reserve = stats.total_pages / 8 > 64u * MIB_PAGES ? stats.total_pages / 8
                                                                : 64u * MIB_PAGES;
    uint64_t spare = stats.free_pages > reserve ? stats.free_pages - reserve : 0;
    uint64_t target = want_mib != 0 ? want_mib * MIB_PAGES : spare;
    if (target > spare) {
        kprintf("memtest: only %lu MiB can be spared (%lu MiB free, %lu MiB kept for the "
                "system); testing that\n", (unsigned long)(spare / MIB_PAGES),
                (unsigned long)(stats.free_pages / MIB_PAGES),
                (unsigned long)(reserve / MIB_PAGES));
        target = spare;
    }
    if (target < SMALL_PAGES) {
        kprintf("memtest: too little free memory to test\n");
        return -ENOMEM;
    }

    struct chunk *chunks = kmalloc(sizeof *chunks * MAX_CHUNKS);
    if (chunks == NULL) {
        kprintf("memtest: out of memory\n");
        return -ENOMEM;
    }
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
    kprintf("memtest: testing %lu MiB of free RAM, %lu pass%s of %d patterns "
            "(Ctrl+C stops)\n", (unsigned long)(taken / MIB_PAGES), (unsigned long)passes,
            passes == 1 ? "" : "es", MEMTEST_PATTERNS);

    uint64_t mark = shell_break_mark();
    uint64_t started = timer_uptime_ms();
    uint64_t wrong = 0, shown = 0;
    bool stopped = false;
    uint64_t seed = memtest_mix(timer_uptime_ns());
    for (uint64_t pass = 1; pass <= passes && !stopped; pass++) {
        for (int pattern = 0; pattern < MEMTEST_PATTERNS && !stopped; pattern++) {
            kprintf("  pass %lu/%lu: %-22s", (unsigned long)pass, (unsigned long)passes,
                    memtest_pattern_name(pattern));
            for (uint32_t i = 0; i < used && !stopped; i++) {
                memtest_fill(phys_to_virt(chunks[i].phys), chunks[i].pages * 4096ull,
                             chunks[i].phys, pattern, seed);
                if ((i & 15) == 15) {
                    thread_yield();
                    stopped = shell_break_pressed(mark);
                }
            }
            uint64_t found = 0;
            for (uint32_t i = 0; i < used && !stopped; i++) {
                uint64_t bad = 0, expected = 0, actual = 0;
                uint64_t n = memtest_check(phys_to_virt(chunks[i].phys),
                                           chunks[i].pages * 4096ull, chunks[i].phys, pattern,
                                           seed, &bad, &expected, &actual);
                if (n != 0) {
                    if (found == 0)
                        kprintf("\n");
                    if (shown < MAX_SHOWN)
                        kprintf("    BAD at %#lx: wrote %016lx, read %016lx (bits %016lx)%s\n",
                                (unsigned long)bad, (unsigned long)expected,
                                (unsigned long)actual, (unsigned long)(expected ^ actual),
                                n > 1 ? " and more in the same 2 MiB" : "");
                    shown++;
                    found += n;
                }
                if ((i & 15) == 15) {
                    thread_yield();
                    stopped = shell_break_pressed(mark);
                }
            }
            wrong += found;
            if (stopped)
                kprintf(" stopped\n");
            else if (found == 0)
                kprintf(" ok\n");
            else
                kprintf("    %lu wrong word%s\n", (unsigned long)found, found == 1 ? "" : "s");
            seed = memtest_mix(seed);
        }
    }
    give_back(chunks, used);
    kfree(chunks);

    uint64_t seconds = (timer_uptime_ms() - started) / 1000;
    if (wrong == 0)
        kprintf("memtest: no errors in %lu MiB (%lu s)%s\n", (unsigned long)(taken / MIB_PAGES),
                (unsigned long)seconds, stopped ? " - stopped before the end" : "");
    else
        kprintf("memtest: %lu WRONG WORD%s - this RAM is faulty. Copy what matters off the "
                "computer, then have the memory checked or replaced.\n", (unsigned long)wrong,
                wrong == 1 ? "" : "S");
    return (int64_t)wrong;
}

void cmd_memtest(const char *args)
{
    (void)memtest_run(args);
}
