/*
 * mm_soak_test.c - memory pressure, for a long time (K851, the pressure
 * soak after compressed memory; docs/COMPRESSED_MEMORY.md section 6).
 *
 * Eight programs (`maptest churn`) together want about 1.2 times the RAM
 * that is free when the soak starts; 9 of 10 touches go to a hot tenth
 * of each program's memory, the rest anywhere. They start one after another, each
 * once the one before has filled its memory, as programs do: the later
 * ones' promises fit only because the earlier ones' cold pages are
 * compressed for room (a refused promise compresses, K851), and their
 * touches then bring pages back while RAM is full (the fault path
 * compresses again). Each touches a small share of its
 * pages at random, checks each page it touches (its pattern, and the
 * counter it last wrote there) and counts it up - so most of its memory
 * goes cold and is compressed by the memory keeper and the fault path,
 * while the rest is written all the time. Every CYCLE_S seconds all four
 * are told to finish (each checks every page once more and exits 0 if no
 * write was lost) and four new ones start: exit and unmap with
 * compressed pages, under pressure, again and again.
 *
 * Checked: no program lost a write (exit 3), crashed or ended for any
 * other reason than the out-of-memory path or a refused file of its own
 * (exit 5: /tmp needs RAM too, and RAM is at the reserve); every program started; the
 * kernel is still here; at the end the pool holds what it held before,
 * and free RAM comes back to within 5 % of where it began. Reported:
 * cycles, programs, the most compressed and the pool at its largest, the
 * lowest free RAM, and programs the out-of-memory path ended (allowed -
 * the promise counts half the saving - but counted and shown).
 *
 * Programs past the first few each wait for the one before, so a cycle
 * is at least that long; a soak shorter than one cycle still ends each
 * program and checks it.
 *
 * HOW LONG: SOAK_DEFAULT_S in `make test`; the boot option
 * mm.soak=SECONDS runs it longer: `make test-mm-soak SOAK_SECONDS=900`.
 */
#include <stdint.h>
#include "test/ktest.h"
#include "mm/compressed.h"
#include "mm/pmm.h"
#include "mm/memory.h"
#include "mm/user_memory.h"
#include "abi/memory.h"
#include "fs/vfs.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "boot/boot_info.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "lib/kprintf.h"

#define SOAK_DEFAULT_S  20
#define SOAK_MAX_S      (24u * 3600u)
#define CYCLE_S         60
#define WORKERS         8
#define TOUCH_SHARE     "256"           /* pages / 256 touched a round  */

static uint32_t soak_seconds(void)
{
    char v[16];
    if (!boot_cmdline_value(boot_info()->cmdline, "mm.soak", v, sizeof v) || v[0] == '\0')
        return SOAK_DEFAULT_S;
    uint64_t s = 0;
    for (const char *p = v; *p != '\0'; p++) {
        if (*p < '0' || *p > '9' || s > SOAK_MAX_S)
            return SOAK_DEFAULT_S;      /* not a number: the short run */
        s = s * 10 + (uint64_t)(*p - '0');
    }
    if (s == 0)
        return SOAK_DEFAULT_S;
    return s > SOAK_MAX_S ? SOAK_MAX_S : (uint32_t)s;
}

static size_t soak_go_failed;      /* GO files that could not be made */

struct worker {
    struct process *p;
    char ready[32], go[32];
};

static int worker_start(struct worker *w, int id, size_t pages)
{
    ksnprintf(w->ready, sizeof w->ready, "/tmp/ksoak%d.ready", id);
    ksnprintf(w->go, sizeof w->go, "/tmp/ksoak%d.go", id);
    vfs_unlink(w->ready);
    vfs_unlink(w->go);
    char count[16];
    ksnprintf(count, sizeof count, "%zu", pages);
    /* 9 touches in 10 in a hot tenth, as programs use memory: the rest
     * is cold, which is what compression is for. Touches spread evenly
     * over more than RAM thrash on any system (K853). */
    const char *argv[] = { "maptest", "churn", count, w->ready, w->go, TOUCH_SHARE, "1" };
    struct cred root = CRED_ROOT;
    w->p = NULL;
    return process_spawn_as("maptest", argv, 7, NULL, "/", 0, &root, &w->p);
}

/* Tell it to finish and wait: its exit code (-99999: it didn't end). */
static int worker_end(struct worker *w)
{
    int code = -99999;
    if (w->p == NULL)
        return code;
    /* GO, checked: under pressure making it can fail (said, and tried
     * again for half a minute). */
    struct vfs_file *f;
    int made = -1;
    for (int tries = 0; tries < 300; tries++) {
        made = vfs_open(w->go, FILE_WRITE | FILE_CREATE, &f);
        if (made == 0) {
            vfs_close(f);
            break;
        }
        if (tries == 0)
            kprintf("    making %s failed: %d (tried again)\n", w->go, made);
        thread_sleep_ms(100);
    }
    if (made != 0)
        soak_go_failed++;
    /* Not ended within a minute: say where it is, twice 5 s apart (is it
     * moving?), then give it the rest of its time. */
    if (process_wait(w->p, &code, false, timer_deadline_ms(60000)) < 0) {
        for (int look = 0; look < 2; look++) {
            kprintf("    slow to end: process %ld, %zu private and %zu compressed pages\n",
                    (long)w->p->pid, __atomic_load_n(&w->p->private_pages, __ATOMIC_RELAXED),
                    __atomic_load_n(&w->p->compressed_pages, __ATOMIC_RELAXED));
            process_report_threads(w->p);
            if (process_wait(w->p, &code, false, timer_deadline_ms(5000)) == 0)
                break;
        }
    }
    if (w->p->state == PROCESS_ALIVE &&
        process_wait(w->p, &code, false, timer_deadline_ms(235000)) < 0) {
        process_kill(w->p);
        process_wait(w->p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(w->p);
    w->p = NULL;
    vfs_unlink(w->ready);
    vfs_unlink(w->go);
    return code;
}

KTEST(mm_pressure_soak_compresses_under_pressure_and_loses_nothing)
{
    uint32_t seconds = soak_seconds();
    soak_go_failed = 0;
    struct compressed_stats before, st;
    struct user_memory_stats um_before, um_after;
    compressed_get_stats(&before);
    user_memory_get_stats(&um_before);
    size_t free_start = pmm_free_pages_now();
    /* 1.2 times the free RAM, in eight programs (at 1.3 with a quarter
     * of every page incompressible, the QEMU test machine thrashes:
     * K853). */
    size_t pages = free_start * 12 / 10 / WORKERS;
    if (pages > 65536)
        pages = 65536;
    kprintf("    %u s: %d programs of %zu pages each, %zu pages free at the start\n",
            (unsigned)seconds, WORKERS, pages, free_start);

    struct worker w[WORKERS] = { 0 };
    size_t cycles = 0, started = 0, spawn_failed = 0, lost = 0, ended_oom = 0, crashed = 0;
    size_t other = 0, refused = 0, most_compressed = 0, most_pool = 0, least_free = SIZE_MAX;
    int first_bad = 0;
    uint64_t end = timer_deadline_ms((uint64_t)seconds * 1000);
    while (timer_ticks() < end) {
        for (int i = 0; i < WORKERS; i++) {
            if (worker_start(&w[i], i, pages) != 0) {
                spawn_failed++;
                continue;
            }
            started++;
            /* Filled (or ended: its exit code tells) before the next. */
            struct file_info info;
            uint64_t filled = timer_deadline_ms(60000);
            while (vfs_stat(w[i].ready, &info) < 0 && timer_ticks() < filled &&
                   __atomic_load_n(&w[i].p->state, __ATOMIC_ACQUIRE) == PROCESS_ALIVE)
                thread_sleep_ms(20);
        }
        uint64_t cycle_end = timer_deadline_ms(CYCLE_S * 1000);
        while (timer_ticks() < cycle_end && timer_ticks() < end) {
            compressed_get_stats(&st);
            if (st.pages > most_compressed)
                most_compressed = st.pages;
            if (st.pool_pages > most_pool)
                most_pool = st.pool_pages;
            size_t now = pmm_free_pages_now();
            if (now < least_free)
                least_free = now;
            thread_sleep_ms(100);
        }
        for (int i = 0; i < WORKERS; i++) {
            if (w[i].p == NULL)
                continue;
            int64_t pid = w[i].p->pid;
            uint64_t asked = timer_uptime_ms();
            int code = worker_end(&w[i]);
            if (code == 0)
                continue;
            kprintf("    program %d (process %ld) ended with %d, %lu ms after it was told\n",
                    i, (long)pid, code, (unsigned long)(timer_uptime_ms() - asked));
            if (code == 3)
                lost++;
            else if (code == 5)
                refused++;      /* its own small file refused: RAM at the reserve */
            else if (code == EXIT_OUT_OF_MEMORY)
                ended_oom++;
            else if (code <= EXIT_CRASHED(0) && code > EXIT_CRASHED(256))
                crashed++;
            else
                other++;
            if (first_bad == 0)
                first_bad = code;
        }
        cycles++;
        kprintf("    cycle %zu: compressed at most %zu pages in %zu pool pages, least free "
                "%zu; lost %zu, out of memory %zu, file refused %zu, crashed %zu, other %zu\n",
                cycles, most_compressed, most_pool, least_free, lost, ended_oom, refused,
                crashed, other);
    }
    /* What was compressed goes back with the programs; the caches may
     * hold some RAM a while, hence the margin. */
    thread_sleep_ms(500);
    compressed_get_stats(&st);
    user_memory_get_stats(&um_after);
    size_t free_end = pmm_free_pages_now();
    kprintf("    %zu cycles, %zu programs; compressed %lu pages in all, brought back %lu, "
            "refused %lu; free %zu -> %zu; out-of-memory events %lu; first bad exit %d\n",
            cycles, started, (unsigned long)(st.stored_total - before.stored_total),
            (unsigned long)(st.loaded_total - before.loaded_total),
            (unsigned long)(st.refused_total - before.refused_total), free_start, free_end,
            (unsigned long)(um_after.out_of_memory - um_before.out_of_memory), first_bad);

    KCHECK(cycles > 0);
    KCHECK_EQ(soak_go_failed, 0);
    KCHECK_EQ(spawn_failed, 0);
    KCHECK_EQ(lost, 0);
    KCHECK_EQ(crashed, 0);
    KCHECK_EQ(other, 0);
    KCHECK(most_compressed > 0);
    KCHECK_EQ(st.pages, before.pages);
    KCHECK_EQ(st.pool_pages, before.pool_pages);
    KCHECK(free_end + free_start / 20 >= free_start);
}
