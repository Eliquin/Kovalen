/*
 * compressed_test.c - tests for compressed memory (K851,
 * docs/COMPRESSED_MEMORY.md): the pool (mm/compressed.c), parked page-
 * table entries (mm/vmm.c, PARKED PAGES), and a real program whose cold
 * pages are compressed and come back intact (proc/process_memory.c).
 *
 * Each test gathers what it found, cleans up, and only then checks: a
 * failed check returns at once.
 */
#include <stdint.h>
#include "mm/compressed.h"
#include "mm/vmm.h"
#include "mm/pmm.h"
#include "mm/memory.h"
#include "mm/user_memory.h"
#include "arch/x86_64/paging.h"
#include "fs/vfs.h"
#include "proc/process.h"
#include "proc/cred.h"

#include "sched/thread.h"
#include "drivers/timer.h"
#include "lib/errno.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "test/ktest.h"

/* A page that compresses well: text, varied by `seed`. */
static void text_page(uint8_t *page, unsigned seed)
{
    static const char words[] = "the cold pages of a program wait here, squeezed ";
    for (size_t b = 0; b < PAGE_SIZE; b++)
        page[b] = (uint8_t)words[(b + seed) % (sizeof words - 1)];
    page[0] = (uint8_t)seed;
}

/* A fresh page for the test, through the direct map (NULL: none). */
static uint8_t *test_page(phys_addr_t *frame)
{
    *frame = pmm_alloc_page();
    return *frame != PHYS_NULL ? phys_to_virt(*frame) : NULL;
}

#define MANY 200

/* K1175: the pool's directory and first descriptor page are made at boot
 * (compressed_init), so the first compression - when RAM is short -
 * needs no RAM for its bookkeeping, and the first out-of-memory test of a
 * run (running_out_of_ram_ends_the_biggest_program_instead, alone or with
 * only src/proc's tests) no longer finds those two pages "leaked". */
KTEST(compressed_pool_bookkeeping_is_made_at_boot)
{
    struct compressed_stats st;
    compressed_get_stats(&st);
    KCHECK(compressed_boot_pages_made_for_tests());
    KCHECK(st.meta_pages >= 2);
}

KTEST(compressed_pool_stores_brings_back_and_gives_back_its_pages)
{
    struct compressed_stats before, full, after;
    compressed_get_stats(&before);
    phys_addr_t fa, fb;
    uint8_t *a = test_page(&fa), *b = test_page(&fb);
    KCHECK(a != NULL && b != NULL);

    /* One page there and back. */
    text_page(a, 7);
    uint64_t h = 0;
    int stored = compressed_store(a, &h);
    memset(b, 0xee, PAGE_SIZE);
    int loaded = stored == 0 ? compressed_load(h, b) : -1;
    bool same = loaded == 0 && memcmp(a, b, PAGE_SIZE) == 0;
    if (stored == 0)
        compressed_free(h);

    /* The zero page needs no pool space. */
    memset(a, 0, PAGE_SIZE);
    uint64_t hz = 0;
    int zero_stored = compressed_store(a, &hz);
    memset(b, 0x11, PAGE_SIZE);
    int zero_loaded = zero_stored == 0 ? compressed_load(hz, b) : -1;
    bool zero_same = zero_loaded == 0 && memcmp(a, b, PAGE_SIZE) == 0;
    if (zero_stored == 0)
        compressed_free(hz);

    /* Noise doesn't compress: refused, nothing kept. */
    random_bytes(a, PAGE_SIZE);
    uint64_t hr = 0;
    int noise = compressed_store(a, &hr);

    /* Many pages: pool pages fill and all go back when freed. */
    static uint64_t handles[MANY];
    size_t kept = 0;
    for (unsigned i = 0; i < MANY; i++) {
        text_page(a, i);
        if (compressed_store(a, &handles[kept]) == 0)
            kept++;
    }
    compressed_get_stats(&full);
    bool strict_was = compressed_strict();
    compressed_set_strict(false);
    uint64_t counted_default = compressed_counted_pages();
    compressed_set_strict(true);
    uint64_t counted_strict = compressed_counted_pages();
    compressed_set_strict(strict_was);
    /* Each comes back as it was. */
    size_t wrong = 0;
    for (unsigned i = 0; i < kept; i++) {
        text_page(a, i);
        if (compressed_load(handles[i], b) != 0 || memcmp(a, b, PAGE_SIZE) != 0)
            wrong++;
    }
    for (size_t i = 0; i < kept; i++)
        compressed_free(handles[i]);

    /* A damaged copy is refused, not trusted; it can still be freed. */
    text_page(a, 99);
    uint64_t hd = 0;
    int damaged_stored = compressed_store(a, &hd);
    if (damaged_stored == 0)
        compressed_damage_for_tests(hd);
    int damaged_loaded = damaged_stored == 0 ? compressed_load(hd, b) : 0;
    if (damaged_stored == 0)
        compressed_free(hd);

    /* The cap holds: one more pool page, then -ENOSPC. */
    compressed_get_stats(&after);
    /* (The cap counts the descriptor pages too: review of K877.) */
    compressed_set_cap_for_tests(after.pool_pages + after.meta_pages + 1);
    size_t capped = 0;
    int last = 0;
    for (unsigned i = 0; i < MANY && last == 0; i++) {
        text_page(a, 1000 + i);
        last = compressed_store(a, &handles[capped]);
        if (last == 0)
            capped++;
    }
    for (size_t i = 0; i < capped; i++)
        compressed_free(handles[i]);
    compressed_set_cap_for_tests(0);
    compressed_get_stats(&after);
    pmm_free_page(fa);
    pmm_free_page(fb);

    KCHECK_EQ(stored, 0);
    KCHECK(h != COMPRESSED_ZERO);
    KCHECK(same);
    KCHECK_EQ(zero_stored, 0);
    KCHECK_EQ(hz, COMPRESSED_ZERO);
    KCHECK(zero_same);
    KCHECK_EQ(noise, -E2BIG);
    KCHECK_EQ(kept, MANY);
    KCHECK_EQ(wrong, 0);
    KCHECK(full.pool_pages > before.pool_pages);
    KCHECK(full.pool_pages - before.pool_pages < MANY / 4);    /* > 4 per pool page */
    /* The owner's rule: the pool's pages (its descriptor pages with them,
     * review of K877), plus half the saving by default. */
    uint64_t pool_ram = full.pool_pages + full.meta_pages;
    KCHECK(full.meta_pages > 0);
    KCHECK_EQ(counted_strict, pool_ram);
    KCHECK_EQ(counted_default, pool_ram + (full.pages - pool_ram) / 2);
    KCHECK_EQ(damaged_stored, 0);
    KCHECK_EQ(damaged_loaded, -EIO);
    KCHECK_EQ(last, -ENOSPC);
    KCHECK(capped > 0);
    /* Everything went back. */
    KCHECK_EQ(after.pages, before.pages);
    KCHECK_EQ(after.pool_pages, before.pool_pages);
    KCHECK_EQ(after.bytes, before.bytes);
}

static void count_frame(phys_addr_t frame, void *context)
{
    (void)frame;
    (*(size_t *)context)++;
}

#define PARK_VA 0x10000000ul

KTEST(vmm_parks_a_page_and_brings_it_back)
{
    struct compressed_stats before, after;
    compressed_get_stats(&before);
    struct address_space *space = vmm_space_create();
    KCHECK(space != NULL);
    phys_addr_t frame, fresh = PHYS_NULL;
    uint8_t *page = test_page(&frame);
    KCHECK(page != NULL);
    text_page(page, 3);
    static uint8_t copy[PAGE_SIZE];
    memcpy(copy, page, PAGE_SIZE);
    const unsigned flags = VMM_USER | VMM_WRITE;
    int mapped = vmm_map_page(space, PARK_VA, frame, flags);

    /* Never used through the CPU (no accessed bit): parked at once. */
    struct vmm_parked_page list[4];
    struct vmm_unmap_batch batch = { 0 };
    uintptr_t next = 0;
    int64_t parked = vmm_park_scan(space, PARK_VA, 1, true, &batch, list, 4, &next);
    vmm_unmap_batch_flush(&batch);
    phys_addr_t parked_frame = list[0].frame;   /* (list is used again below) */
    uint64_t value = 0;
    enum vmm_park_state pending = vmm_park_state(space, PARK_VA, &value);
    uint64_t pending_value = value;
    int over = vmm_map_page(space, PARK_VA, frame, flags);   /* never over it */
    /* A touch while pending takes the frame back. */
    int restored = vmm_park_restore(space, PARK_VA, frame, flags, false);
    phys_addr_t now = PHYS_NULL;
    bool present = vmm_query(space, PARK_VA, &now, NULL) && now == frame;

    /* Parked again and stored: the frame is free, the entry holds the
     * handle. */
    batch = (struct vmm_unmap_batch){ 0 };
    int64_t parked2 = vmm_park_scan(space, PARK_VA, 1, true, &batch, list, 4, &next);
    vmm_unmap_batch_flush(&batch);
    uint64_t handle = 0;
    int stored = compressed_store(page, &handle);
    int finished = stored == 0 ? vmm_park_finish(space, PARK_VA, frame, handle) : -1;
    int finished_again = vmm_park_finish(space, PARK_VA, frame, handle);
    if (finished == 0)
        pmm_free_page(frame);
    enum vmm_park_state compressed = vmm_park_state(space, PARK_VA, &value);
    uint64_t compressed_value = value;

    /* A touch: decompressed into a fresh page, mapped there. */
    uint8_t *back = test_page(&fresh);
    int unparked = back != NULL && finished == 0
                 ? vmm_unpark_compressed(space, PARK_VA, handle, fresh, flags, compressed_load)
                 : -1;
    if (unparked == 0)
        compressed_free(handle);
    bool intact = unparked == 0 && memcmp(back, copy, PAGE_SIZE) == 0;

    /* Unmapping frees a compressed entry's handle (and counts it). */
    batch = (struct vmm_unmap_batch){ 0 };
    int64_t parked3 = vmm_park_scan(space, PARK_VA, 1, true, &batch, list, 4, &next);
    vmm_unmap_batch_flush(&batch);
    uint64_t handle3 = 0;
    int stored3 = compressed_store(back, &handle3);
    int finished3 = stored3 == 0 ? vmm_park_finish(space, PARK_VA, fresh, handle3) : -1;
    if (finished3 == 0)
        pmm_free_page(fresh);
    size_t frames = 0, freed_handles = 0;
    vmm_unmap_range_counted(space, PARK_VA, 1, count_frame, &frames, &freed_handles);

    /* Destroying a space frees a compressed entry's handle too. */
    phys_addr_t f4;
    uint8_t *p4 = test_page(&f4);
    int64_t parked4 = 0;
    int finished4 = -1;
    if (p4 != NULL) {
        text_page(p4, 4);
        vmm_map_page(space, PARK_VA + PAGE_SIZE, f4, flags);
        batch = (struct vmm_unmap_batch){ 0 };
        parked4 = vmm_park_scan(space, PARK_VA + PAGE_SIZE, 1, true, &batch, list, 4, &next);
        vmm_unmap_batch_flush(&batch);
        uint64_t h4 = 0;
        if (compressed_store(p4, &h4) == 0) {
            finished4 = vmm_park_finish(space, PARK_VA + PAGE_SIZE, f4, h4);
            if (finished4 == 0)
                pmm_free_page(f4);
            else
                compressed_free(h4);
        }
    }
    /* Its table holds that compressed entry and one present page: taking
     * the present one away must keep the table (and the entry). */
    phys_addr_t f5;
    enum vmm_park_state kept = VMM_NOT_PARKED;
    if (test_page(&f5) != NULL) {
        size_t frames5 = 0, handles5 = 0;
        if (vmm_map_page(space, PARK_VA + 2 * PAGE_SIZE, f5, flags) == 0)
            vmm_unmap_range_counted(space, PARK_VA + 2 * PAGE_SIZE, 1, count_frame,
                                    &frames5, &handles5);
        pmm_free_page(f5);
        uint64_t v5;
        kept = vmm_park_state(space, PARK_VA + PAGE_SIZE, &v5);
    }
    vmm_space_destroy(space);
    compressed_get_stats(&after);

    KCHECK_EQ(kept, VMM_PARKED_COMPRESSED);
    KCHECK_EQ(mapped, 0);
    KCHECK_EQ(parked, 1);
    KCHECK_EQ(parked_frame, frame);
    KCHECK_EQ(pending, VMM_PARKED_PENDING);
    KCHECK_EQ(pending_value, frame);
    KCHECK_EQ(over, -EEXIST);
    KCHECK_EQ(restored, 0);
    KCHECK(present);
    KCHECK_EQ(parked2, 1);
    KCHECK_EQ(stored, 0);
    KCHECK_EQ(finished, 0);
    KCHECK_EQ(finished_again, -ENOENT);
    KCHECK_EQ(compressed, VMM_PARKED_COMPRESSED);
    KCHECK_EQ(compressed_value, handle);
    KCHECK_EQ(unparked, 0);
    KCHECK(intact);
    KCHECK_EQ(parked3, 1);
    KCHECK_EQ(finished3, 0);
    KCHECK_EQ(frames, 0);
    KCHECK_EQ(freed_handles, 1);
    KCHECK_EQ(parked4, 1);
    KCHECK_EQ(finished4, 0);
    KCHECK_EQ(after.pages, before.pages);
    KCHECK_EQ(after.pool_pages, before.pool_pages);
}

/* --- a real program ------------------------------------------------------ */

#define COLD_READY "/tmp/kcold.ready"
#define COLD_GO    "/tmp/kcold.go"

struct cold_run {
    const char *ready_path, *go_path;   /* NULL: COLD_READY, COLD_GO */
    struct process *p;
    int spawned;
    bool ready;
    uintptr_t buffer;
};

/* Start `maptest cold PAGES` and wait for it to fill its memory. */
static void cold_start(struct cold_run *run, const char *pages)
{
    if (run->ready_path == NULL) {
        run->ready_path = COLD_READY;
        run->go_path = COLD_GO;
    }
    vfs_unlink(run->ready_path);
    vfs_unlink(run->go_path);
    const char *argv[] = { "maptest", "cold", pages, run->ready_path, run->go_path };
    struct cred root = CRED_ROOT;
    run->p = NULL;
    run->buffer = 0;
    run->spawned = process_spawn_as("maptest", argv, 5, NULL, "/", 0, &root, &run->p);
    struct file_info info;
    uint64_t deadline = timer_deadline_ms(10000);
    while (run->spawned == 0 && (vfs_stat(run->ready_path, &info) < 0 || info.size < 16) &&
           timer_ticks() < deadline)
        thread_sleep_ms(10);
    run->ready = run->spawned == 0 && vfs_stat(run->ready_path, &info) == 0 && info.size >= 16;
    struct vfs_file *f;
    char text[16];
    if (run->ready && vfs_open(run->ready_path, FILE_READ, &f) == 0) {
        if (vfs_read(f, text, 16) == 16) {
            for (int i = 0; i < 16; i++) {
                char c = text[i];
                unsigned d = c >= '0' && c <= '9' ? (unsigned)(c - '0')
                           : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) : 0;
                run->buffer = (run->buffer << 4) | d;
            }
        }
        vfs_close(f);
    }
    run->ready = run->ready && run->buffer != 0;
}

/* Let it give back the second half of its memory; true once it has (it
 * then waits, touching nothing, for cold_end). */
static bool cold_half(struct cold_run *run)
{
    if (run->p == NULL)
        return false;
    struct vfs_file *f;
    if (vfs_open(run->go_path, FILE_WRITE | FILE_CREATE, &f) == 0)
        vfs_close(f);
    struct file_info info;
    uint64_t deadline = timer_deadline_ms(10000);
    while (vfs_stat(run->ready_path, &info) == 0 && timer_ticks() < deadline)
        thread_sleep_ms(10);
    return vfs_stat(run->ready_path, &info) < 0;
}

/* Let it check its memory; its exit code (-99999: it didn't end). */
static int cold_end(struct cold_run *run)
{
    int code = -99999;
    if (run->p == NULL)
        return code;
    vfs_unlink(run->go_path);
    if (process_wait(run->p, &code, false, timer_deadline_ms(20000)) < 0) {
        process_kill(run->p);
        process_wait(run->p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(run->p);
    run->p = NULL;
    vfs_unlink(run->ready_path);
    vfs_unlink(run->go_path);
    return code;
}

static int cold_finish(struct cold_run *run)
{
    cold_half(run);
    return cold_end(run);
}

/* Compressed entries in [start, start + pages pages) of p. */
static size_t count_compressed(struct process *p, uintptr_t start, size_t pages)
{
    size_t n = 0;
    for (size_t i = 0; i < pages; i++) {
        uint64_t handle;
        n += vmm_park_state(p->space, start + i * PAGE_SIZE, &handle) == VMM_PARKED_COMPRESSED;
    }
    return n;
}

KTEST(compressing_a_program_keeps_its_memory_intact_and_gives_its_ram_back)
{
    struct compressed_stats before, during, after;
    compressed_get_stats(&before);
    struct cold_run run = { 0 };
    cold_start(&run, "512");
    size_t first = 0, again = 1, second = 0, compressed = 0, private_before = 0, private_after = 0;
    if (run.ready) {
        private_before = __atomic_load_n(&run.p->private_pages, __ATOMIC_RELAXED);
        /* The first walk only clears the accessed bits; a page still
         * unused a quarter of a second on is cold. */
        first = process_compress_cold(run.p, SIZE_MAX, false);
        /* At once again: too soon to call anything cold. */
        again = process_compress_cold(run.p, SIZE_MAX, false);
        thread_sleep_ms(PROCESS_COLD_MS + 50);
        second = process_compress_cold(run.p, SIZE_MAX, false);
        compressed = __atomic_load_n(&run.p->compressed_pages, __ATOMIC_RELAXED);
        private_after = __atomic_load_n(&run.p->private_pages, __ATOMIC_RELAXED);
    }
    compressed_get_stats(&during);
    /* The second half given back while compressed: what the program
     * counts as compressed is what its first half still holds. */
    bool halved = cold_half(&run);
    size_t counted_half = 0, held_half = 0;
    if (halved) {
        counted_half = __atomic_load_n(&run.p->compressed_pages, __ATOMIC_RELAXED);
        held_half = count_compressed(run.p, run.buffer, 256);
    }
    int code = cold_end(&run);
    compressed_get_stats(&after);
    kprintf("    %zu pages compressed into %lu pool pages\n", compressed,
            (unsigned long)(during.pool_pages - before.pool_pages));

    KCHECK_EQ(run.spawned, 0);
    KCHECK(run.ready);
    KCHECK_EQ(first, 0);
    KCHECK_EQ(again, 0);
    /* Its 384 compressible pages at least (the 128 of noise stay); the
     * RAM given back is those pages less the pool pages they took. */
    KCHECK(compressed >= 384);
    KCHECK_EQ(second, compressed - (size_t)(during.pool_pages - before.pool_pages));
    KCHECK(halved);
    KCHECK(held_half > 0 && held_half < compressed);
    KCHECK_EQ(counted_half, held_half);
    KCHECK(private_before - private_after >= compressed - 8);
    KCHECK(during.refused_total - before.refused_total >= 128);
    KCHECK(during.zero_pages - before.zero_pages >= 128);
    /* The program found every page as it left it, after half of them
     * were unmapped while compressed. */
    KCHECK_EQ(code, 0);
    /* Nothing stayed in the pool. */
    KCHECK_EQ(after.pages, before.pages);
    KCHECK_EQ(after.pool_pages, before.pool_pages);
}

/* K877 (outside review): the whole life of a page whose pool page was
 * overwritten - every byte, where its header used to be too. The fault
 * fails and ends the program; its address space's teardown then frees the
 * parked handle, and the kernel goes on (it panicked there before). */
KTEST(a_scribbled_pool_page_ends_its_program_and_its_teardown_frees)
{
    struct compressed_stats before, after;
    compressed_get_stats(&before);
    struct cold_run run = { 0 };
    cold_start(&run, "64");
    size_t freed = 0;
    enum vmm_park_state state = VMM_NOT_PARKED;
    if (run.ready) {
        process_compress_cold(run.p, SIZE_MAX, false);
        thread_sleep_ms(PROCESS_COLD_MS + 50);
        /* Its pages in pool pages of their own: the scribble hits no one
         * else's (the pool's pages are shared). */
        compressed_fresh_pages_for_tests(true);
        freed = process_compress_cold(run.p, SIZE_MAX, false);
        compressed_fresh_pages_for_tests(false);
        uint64_t handle = 0;
        state = vmm_park_state(run.p->space, run.buffer + PAGE_SIZE, &handle);
        if (state == VMM_PARKED_COMPRESSED && handle != COMPRESSED_ZERO)
            compressed_scribble_pool_page_for_tests(handle, 0xa5);
    }
    int code = cold_finish(&run);           /* the touch, the end, the teardown */
    compressed_get_stats(&after);
    kprintf("    the program ended with %d\n", code);
    KCHECK_EQ(run.spawned, 0);
    KCHECK(run.ready);
    KCHECK(freed > 0);
    KCHECK_EQ(state, VMM_PARKED_COMPRESSED);
    KCHECK(code != 0 && code != 3 && code != -99999);
    /* Every handle of the program was freed, the pool page with them. */
    KCHECK_EQ(after.pages, before.pages);
    KCHECK_EQ(after.pool_pages, before.pool_pages);
}

KTEST(a_damaged_compressed_page_ends_only_its_program)
{
    struct compressed_stats before, after;
    compressed_get_stats(&before);
    struct cold_run run = { 0 };
    cold_start(&run, "64");
    size_t freed = 0;
    enum vmm_park_state state = VMM_NOT_PARKED;
    if (run.ready) {
        process_compress_cold(run.p, SIZE_MAX, false);
        thread_sleep_ms(PROCESS_COLD_MS + 50);
        freed = process_compress_cold(run.p, SIZE_MAX, false);
        /* Page 1 holds text: stored in the pool. Damage its copy. */
        uint64_t handle = 0;
        state = vmm_park_state(run.p->space, run.buffer + PAGE_SIZE, &handle);
        if (state == VMM_PARKED_COMPRESSED && handle != COMPRESSED_ZERO)
            compressed_damage_for_tests(handle);
    }
    int code = cold_finish(&run);
    compressed_get_stats(&after);
    kprintf("    the program ended with %d\n", code);

    KCHECK_EQ(run.spawned, 0);
    KCHECK(run.ready);
    KCHECK(freed > 0);
    KCHECK_EQ(state, VMM_PARKED_COMPRESSED);
    /* It ended (not with its own "all intact" or "a page differs"), and
     * the kernel goes on - this test is still running. */
    KCHECK(code != 0 && code != 3 && code != -99999);
    KCHECK_EQ(after.pages, before.pages);
    KCHECK_EQ(after.pool_pages, before.pool_pages);
}

/*
 * A promise the machine can't make compresses cold pages for room (K851,
 * docs/COMPRESSED_MEMORY.md section 2) - unless promises are strict.
 * The promise room is eaten first, so only compression can make any.
 * A second program asks: the compressor never takes the asker's own
 * memory lock (the asker holds it), so its cold pages are another's.
 */
static size_t eat_promise_room(size_t *eaten)
{
    *eaten = 0;
    for (size_t chunk = 1u << 20; chunk > 0; chunk /= 2)
        while (user_memory_commit(NULL, eaten, SIZE_MAX, chunk) == 0)
            ;
    return *eaten;
}

KTEST(a_refused_promise_compresses_cold_pages_unless_strict)
{
    bool was_strict = compressed_strict();
    struct cold_run run = { 0 };
    cold_start(&run, "512");
    struct cold_run asker = { .ready_path = "/tmp/kcold2.ready", .go_path = "/tmp/kcold2.go" };
    cold_start(&asker, "8");
    int strict_err = 1, loose_err = 1;
    size_t strict_compressed = 1, loose_compressed = 0, eaten = 0, eaten2 = 0;
    if (run.ready && asker.ready) {
        /* No walk first: the retry itself must find cold pages (the soak
         * found a promise refused when nothing had looked yet). */
        compressed_set_strict(true);
        size_t held = 0;
        eaten = eat_promise_room(&held);
        strict_err = process_commit_for_tests(asker.p, 16);
        strict_compressed = __atomic_load_n(&run.p->compressed_pages, __ATOMIC_RELAXED);
        user_memory_uncommit(NULL, &held, held);
        compressed_set_strict(false);
        eaten2 = eat_promise_room(&held);
        loose_err = process_commit_for_tests(asker.p, 16);
        loose_compressed = __atomic_load_n(&run.p->compressed_pages, __ATOMIC_RELAXED);
        user_memory_uncommit(NULL, &held, held);
    }
    compressed_set_strict(was_strict);
    int code = cold_finish(&run);
    int asker_code = cold_finish(&asker);
    kprintf("    strict: %d, %zu compressed; not strict: %d, %zu compressed (%zu, %zu eaten)\n",
            strict_err, strict_compressed, loose_err, loose_compressed, eaten, eaten2);

    KCHECK(run.ready && asker.ready);
    KCHECK_EQ(asker_code, 0);
    KCHECK(eaten > 0 && eaten2 > 0);
    KCHECK_EQ(strict_err, -ENOMEM);
    KCHECK_EQ(strict_compressed, 0);
    KCHECK_EQ(loose_err, 0);
    KCHECK(loose_compressed > 0);
    KCHECK_EQ(code, 0);
}

/*
 * Review K851: a program keeps touching, checking and changing its pages
 * on one processor while the compressor parks and compresses them again
 * and again on another - the fault's restore of a pending page, a finish
 * that loses to it, a page brought back right after it was compressed.
 * No write may be lost, and the program's count of compressed pages must
 * never wrap (it was counted after the entry changed).
 */
KTEST(compressing_while_the_program_writes_loses_nothing)
{
    struct compressed_stats before, after;
    compressed_get_stats(&before);
    vfs_unlink("/tmp/kchurn.ready");
    vfs_unlink("/tmp/kchurn.go");
    const char *argv[] = { "maptest", "churn", "1024", "/tmp/kchurn.ready", "/tmp/kchurn.go" };
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    int spawned = process_spawn_as("maptest", argv, 5, NULL, "/", 0, &root, &p);
    struct file_info info;
    uint64_t deadline = timer_deadline_ms(10000);
    while (spawned == 0 && vfs_stat("/tmp/kchurn.ready", &info) < 0 && timer_ticks() < deadline)
        thread_sleep_ms(10);
    bool ready = spawned == 0 && vfs_stat("/tmp/kchurn.ready", &info) == 0;
    size_t total = 0, most = 0, rounds = 0;
    if (ready) {
        uint64_t end = timer_deadline_ms(3000);
        while (timer_ticks() < end) {
            total += process_compress_cold(p, SIZE_MAX, true);
            size_t now = __atomic_load_n(&p->compressed_pages, __ATOMIC_RELAXED);
            if (now > most)
                most = now;
            rounds++;
            thread_sleep_ms(2);
        }
    }
    int code = -99999;
    if (p != NULL) {
        struct vfs_file *f;
        if (vfs_open("/tmp/kchurn.go", FILE_WRITE | FILE_CREATE, &f) == 0)
            vfs_close(f);
        if (process_wait(p, &code, false, timer_deadline_ms(30000)) < 0) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
            code = -99999;
        }
        process_release(p);
    }
    vfs_unlink("/tmp/kchurn.ready");
    vfs_unlink("/tmp/kchurn.go");
    compressed_get_stats(&after);
    kprintf("    %zu rounds, %zu pages given back in all, at most %zu compressed at once\n",
            rounds, total, most);

    KCHECK_EQ(spawned, 0);
    KCHECK(ready);
    KCHECK(total > 0);
    /* 1024 pages and the 2 of its counters: never more (no wrap). */
    KCHECK(most > 0 && most <= 1026 + 16);
    KCHECK_EQ(code, 0);
    KCHECK_EQ(after.pages, before.pages);
}

/* Review K851-3: a freed slot is wiped, so no compressed copy of a page
 * (a secret) stays behind in the pool. */
KTEST(a_freed_compressed_page_leaves_nothing_behind)
{
    phys_addr_t fa, fb;
    uint8_t *a = test_page(&fa), *b = test_page(&fb);
    KCHECK(a != NULL && b != NULL);
    text_page(a, 7);
    text_page(b, 8);
    uint64_t ha = 0, hb = 0;
    int sa = compressed_store(a, &ha), sb = compressed_store(b, &hb);
    size_t bytes = 0, nonzero = 0, before = 0;
    if (sa == 0 && sb == 0) {
        const uint8_t *slot = compressed_slot_for_tests(ha, &bytes);
        for (size_t i = 0; i < bytes; i++)
            before += slot[i] != 0;
        compressed_free(ha);            /* hb keeps the pool page */
        for (size_t i = 0; i < bytes; i++)
            nonzero += slot[i] != 0;
        compressed_free(hb);
    } else {
        if (sa == 0)
            compressed_free(ha);
        if (sb == 0)
            compressed_free(hb);
    }
    pmm_free_page(fa);
    pmm_free_page(fb);
    KCHECK_EQ(sa, 0);
    KCHECK_EQ(sb, 0);
    KCHECK(before > 0);
    KCHECK_EQ(nonzero, 0);
}

/* K854 and K877 (outside reviews): damaged pool memory. A slot's stored
 * length that reaches past it doesn't make freeing it wipe its neighbour;
 * a whole pool page overwritten (where its header used to be, too) fails
 * every load in it, and every free still goes through - the free a
 * program's teardown does after its load failed panicked before (K877). */
KTEST(damaged_pool_metadata_is_refused_and_never_written_past)
{
    /* Three pages of one class, so three slots of one pool page: 0, 1, 2. */
    struct compressed_stats st_before, st_after;
    compressed_get_stats(&st_before);
    phys_addr_t f[3];
    uint8_t *pg[3];
    uint64_t h[3] = { 0, 0, 0 };
    int s[3];
    /* The first in a pool page of its own, the next two after it (so
     * the page holds only this test's three). */
    for (int i = 0; i < 3; i++) {
        pg[i] = test_page(&f[i]);
        KCHECK(pg[i] != NULL);
        text_page(pg[i], 11);
        compressed_fresh_pages_for_tests(i == 0);
        s[i] = compressed_store(pg[i], &h[i]);
    }
    compressed_fresh_pages_for_tests(false);
    bool laid_out = s[0] == 0 && s[1] == 0 && s[2] == 0 &&
                    (h[0] >> 6) == (h[1] >> 6) && (h[1] >> 6) == (h[2] >> 6) &&   /* gen, index */
                    (h[0] & 63) == 0 && (h[1] & 63) == 1 && (h[2] & 63) == 2;
    int neighbour = -1, scribbled0 = 0, scribbled2 = 0;
    bool count_right = false;
    if (laid_out) {
        /* Slot 1's length runs 100 bytes into slot 2; freeing slot 1
         * must leave slot 2 whole. */
        size_t bytes = 0;
        (void)compressed_slot_for_tests(h[1], &bytes);
        struct compressed_stats mid;
        compressed_get_stats(&mid);
        uint16_t real = compressed_set_length_for_tests(h[1], (uint16_t)(bytes + 100));
        compressed_free(h[1]);
        h[1] = 0;
        /* The count lost the real length, not the damaged one (slots 0
         * and 2 still stored, so it can't hide at zero). */
        compressed_get_stats(&st_after);
        count_right = st_after.bytes == mid.bytes - real;
        neighbour = compressed_load(h[2], pg[2]);
        /* The whole page overwritten, nothing put back: both loads fail,
         * and the frees below (as a teardown's) go through. */
        compressed_scribble_pool_page_for_tests(h[0], 0xff);
        scribbled0 = compressed_load(h[0], pg[0]);
        scribbled2 = compressed_load(h[2], pg[2]);
    }
    for (int i = 0; i < 3; i++) {
        if (s[i] == 0 && h[i] != 0)
            compressed_free(h[i]);
        if (pg[i] != NULL)
            pmm_free_page(f[i]);
    }
    compressed_get_stats(&st_after);
    KCHECK(laid_out);
    KCHECK_EQ(neighbour, 0);
    KCHECK_EQ(scribbled0, -EIO);
    KCHECK_EQ(scribbled2, -EIO);
    /* The pool page went back with its last slot (the frees trusted the
     * descriptor, not the page), and the counts are as before. */
    KCHECK_EQ(st_after.bytes, st_before.bytes);
    KCHECK_EQ(st_after.pool_pages, st_before.pool_pages);
    KCHECK_EQ(st_after.pages, st_before.pages);
    KCHECK(count_right);
}

/* Review K851-3: securityk and the account service are never compressed;
 * review K851-4: a damaged page touched by a system call's copy ends its
 * program too, not only the program's own touch. */
KTEST(protected_services_are_never_compressed_and_damage_ends_the_program)
{
    struct cold_run run = { 0 };
    cold_start(&run, "64");
    size_t protected_freed = 1, freed = 0;
    int write_err = 1, kill_code = 0;
    if (run.ready) {
        run.p->account_service = true;      /* as the account service is */
        process_compress_cold(run.p, SIZE_MAX, false);
        thread_sleep_ms(PROCESS_COLD_MS + 50);
        protected_freed = process_compress_cold(run.p, SIZE_MAX, false);
        run.p->account_service = false;
        process_compress_cold(run.p, SIZE_MAX, false);
        thread_sleep_ms(PROCESS_COLD_MS + 50);
        freed = process_compress_cold(run.p, SIZE_MAX, false);
        uint64_t handle = 0;
        if (vmm_park_state(run.p->space, run.buffer + PAGE_SIZE, &handle) ==
                VMM_PARKED_COMPRESSED && handle != COMPRESSED_ZERO) {
            compressed_damage_for_tests(handle);
            uint8_t byte = 1;
            write_err = process_write_memory(run.p, run.buffer + PAGE_SIZE, &byte, 1);
            kill_code = __atomic_load_n(&run.p->kill_exit_code, __ATOMIC_ACQUIRE);
        }
    }
    int code = cold_finish(&run);
    kprintf("    protected: %zu given back; not: %zu; the copy: %d, ended with %d\n",
            protected_freed, freed, write_err, code);
    KCHECK(run.ready);
    KCHECK_EQ(protected_freed, 0);
    KCHECK(freed > 0);
    KCHECK_EQ(write_err, -EIO);
    KCHECK_EQ(kill_code, EXIT_CRASHED(14));
    KCHECK(code != 0 && code != 3 && code != -99999);
}

/* Review K851-1, made certain: a page brought back the very moment its
 * entry says "compressed" - before the compressor's next line - leaves
 * the program's count right (it was counted first; below 0 would trip
 * the assertion in bring_back) and its memory intact. */
KTEST(a_page_brought_back_the_moment_it_is_compressed_keeps_the_count)
{
    struct cold_run run = { 0 };
    cold_start(&run, "64");
    size_t compressed_after = 1;
    if (run.ready) {
        process_compress_cold(run.p, SIZE_MAX, false);
        thread_sleep_ms(PROCESS_COLD_MS + 50);
        process_compress_race_for_tests(true);
        process_compress_cold(run.p, SIZE_MAX, false);
        process_compress_race_for_tests(false);
        compressed_after = __atomic_load_n(&run.p->compressed_pages, __ATOMIC_RELAXED);
    }
    int code = cold_finish(&run);
    KCHECK(run.ready);
    KCHECK_EQ(compressed_after, 0);     /* each came back at once */
    KCHECK_EQ(code, 0);
}

/* Review of K877: a freed descriptor is reused first and slot 0 first, so
 * without its generation a stale handle came back bit for bit and named
 * the new owner's page. Now it is refused. */
KTEST(a_stale_compressed_handle_never_names_the_next_owners_page)
{
    phys_addr_t fa, fb;
    uint8_t *a = test_page(&fa), *b = test_page(&fb);
    KCHECK(a != NULL && b != NULL);
    uint64_t ha = 0, hb = 0;
    int sa = -1, sb = -1, stale = 0, owner = -1;
    if (a != NULL && b != NULL) {
        text_page(a, 21);
        text_page(b, 21);
        compressed_fresh_pages_for_tests(true);     /* its own page: freed whole */
        sa = compressed_store(a, &ha);
        if (sa == 0)
            compressed_free(ha);                    /* page and descriptor back */
        sb = compressed_store(b, &hb);              /* reuses that descriptor */
        compressed_fresh_pages_for_tests(false);
        if (sa == 0 && sb == 0) {
            stale = compressed_load(ha, a);
            owner = compressed_load(hb, b);
        }
        if (sb == 0)
            compressed_free(hb);
    }
    if (a != NULL)
        pmm_free_page(fa);
    if (b != NULL)
        pmm_free_page(fb);
    KCHECK_EQ(sa, 0);
    KCHECK_EQ(sb, 0);
    /* The same descriptor and slot, another generation. */
    KCHECK_EQ(ha & 0xffffffffull, hb & 0xffffffffull);
    KCHECK(ha != hb);
    KCHECK_EQ(stale, -EIO);
    KCHECK_EQ(owner, 0);
}


/* --- generations never wrap (outside review MM-01, K1771) ---------------- */

#define HANDLE_INDEX(h) (((h) & 0xffffffffull) >> 6)
#define HANDLE_GEN(h)   ((uint32_t)((h) >> COMPRESSED_GEN_SHIFT))

/* The generation was 8 bits: the 256th reuse of a descriptor gave back
 * the handle of its first use bit for bit, and that stale handle decoded
 * again. One page stored and freed over and over (its own pool page, so
 * the descriptor goes back each time and LIFO reuse takes it again): the
 * first handle of a descriptor never comes back and stays refused. Should
 * the descriptor be taken by another store meanwhile, or retire at the
 * top (an earlier test raised it), the count starts again on the
 * descriptor now in use. */
KTEST(a_compressed_handle_never_decodes_again_after_256_reuses)
{
    phys_addr_t fa, fo;
    uint8_t *a = test_page(&fa), *out = test_page(&fo);
    KCHECK(a != NULL && out != NULL);
    enum { WANT = 300, TRIES = 4000 };
    uint64_t first = 0, repeats = 0, reuses = 0, stale_loads = 0;
    int failed = 0;
    if (a != NULL && out != NULL) {
        text_page(a, 41);
        compressed_fresh_pages_for_tests(true);
        for (int t = 0; t < TRIES && reuses < WANT; t++) {
            uint64_t h = 0;
            if (compressed_store(a, &h) != 0) {
                failed++;
                break;
            }
            if (first == 0 || HANDLE_INDEX(h) != HANDLE_INDEX(first)) {
                first = h;              /* a descriptor to follow */
                reuses = 0;
            } else {
                reuses++;
                repeats += h == first;
                /* The live page's descriptor and slot, another
                 * generation: the first handle must not load it. */
                stale_loads += compressed_load(first, out) != -EIO;
            }
            compressed_free(h);
        }
        compressed_fresh_pages_for_tests(false);
    }
    if (a != NULL)
        pmm_free_page(fa);
    if (out != NULL)
        pmm_free_page(fo);
    KCHECK_EQ(failed, 0);
    KCHECK_EQ(reuses, WANT);            /* one descriptor, 300 times again */
    KCHECK_EQ(repeats, 0);
    KCHECK_EQ(stale_loads, 0);
}

/* A descriptor freed at the top generation is retired: its index is never
 * handed out again and none of its handles decodes. */
KTEST(a_compressed_descriptor_at_its_top_generation_is_retired)
{
    phys_addr_t fa, fo;
    uint8_t *a = test_page(&fa), *out = test_page(&fo);
    KCHECK(a != NULL && out != NULL);
    struct compressed_stats before, after;
    compressed_get_stats(&before);
    uint64_t h0 = 0, h1 = 0, h2 = 0, h3 = 0;
    int s0 = -1, s2 = -1, s3 = -1, reused_index = 0, later_failed = 0;
    int l0 = 0, l1 = 0, l2 = 0, l3 = -1;
    if (a != NULL && out != NULL) {
        text_page(a, 43);
        compressed_fresh_pages_for_tests(true);
        s0 = compressed_store(a, &h0);
        if (s0 == 0) {
            /* One below the top: its free bumps it to the top. */
            h1 = compressed_set_generation_for_tests(h0, COMPRESSED_GEN_MAX - 1);
            compressed_free(h1);
            s2 = compressed_store(a, &h2);  /* LIFO: the same descriptor */
            if (s2 == 0)
                compressed_free(h2);        /* at the top: retired */
            s3 = compressed_store(a, &h3);
            if (s3 == 0) {
                /* Every old handle is refused, the new one loads. */
                l0 = compressed_load(h0, out);
                l1 = compressed_load(h1, out);
                l2 = compressed_load(h2, out);
                l3 = compressed_load(h3, out);
                compressed_free(h3);
            }
            /* The retired index never comes back. */
            for (int i = 0; i < 16; i++) {
                uint64_t h;
                if (compressed_store(a, &h) != 0) {
                    later_failed++;
                    continue;
                }
                reused_index += HANDLE_INDEX(h) == HANDLE_INDEX(h0);
                compressed_free(h);
            }
        }
        compressed_fresh_pages_for_tests(false);
    }
    compressed_get_stats(&after);
    if (a != NULL)
        pmm_free_page(fa);
    if (out != NULL)
        pmm_free_page(fo);
    KCHECK_EQ(s0, 0);
    KCHECK_EQ(HANDLE_GEN(h1), COMPRESSED_GEN_MAX - 1);
    KCHECK_EQ(HANDLE_INDEX(h1), HANDLE_INDEX(h0));
    KCHECK_EQ(s2, 0);
    KCHECK_EQ(HANDLE_INDEX(h2), HANDLE_INDEX(h0));
    KCHECK_EQ(HANDLE_GEN(h2), COMPRESSED_GEN_MAX);
    KCHECK(h2 <= COMPRESSED_HANDLE_MAX);
    KCHECK_EQ(s3, 0);
    KCHECK(HANDLE_INDEX(h3) != HANDLE_INDEX(h0));
    KCHECK_EQ(l0, -EIO);
    KCHECK_EQ(l1, -EIO);
    KCHECK_EQ(l2, -EIO);
    KCHECK_EQ(l3, 0);
    KCHECK_EQ(later_failed, 0);
    KCHECK_EQ(reused_index, 0);
    KCHECK(after.retired >= before.retired + 1);
    KCHECK_EQ(after.pages, before.pages);
    KCHECK_EQ(after.pool_pages, before.pool_pages);
}

/* Park the page mapped at `va` (frame `f`) with a handle of generation
 * `gen`: the frame is freed and the entry holds the handle. 0 and
 * *handle, or -1 (the page is left mapped, or nothing was changed). */
static int park_with_generation(struct address_space *space, uintptr_t va, phys_addr_t f,
                                uint32_t gen, uint64_t *handle)
{
    struct vmm_parked_page list[1];
    struct vmm_unmap_batch batch = { 0 };
    uintptr_t next = 0;
    int64_t parked = vmm_park_scan(space, va, 1, true, &batch, list, 1, &next);
    vmm_unmap_batch_flush(&batch);
    if (parked != 1)
        return -1;
    uint64_t h = 0;
    if (compressed_store(phys_to_virt(f), &h) != 0) {
        vmm_park_restore(space, va, f, VMM_USER | VMM_WRITE, false);
        return -1;
    }
    h = compressed_set_generation_for_tests(h, gen);
    if (vmm_park_finish(space, va, f, h) != 0) {
        compressed_free(h);
        return -1;
    }
    pmm_free_page(f);
    *handle = h;
    return 0;
}

/* A parked entry holds a handle whose generation reaches the entry's top
 * bits (handle bit 50 is PTE bit 62): read back exactly, brought back by
 * the fault-side step, freed by an unmap and by the space's teardown (a
 * wrongly decoded handle panics compressed_free). */
KTEST(a_parked_entry_keeps_a_handle_with_high_generation_bits)
{
    struct compressed_stats before, after;
    compressed_get_stats(&before);
    const uint32_t high = COMPRESSED_GEN_MAX - 8;
    const unsigned flags = VMM_USER | VMM_WRITE;
    static uint8_t copy[PAGE_SIZE];
    struct address_space *space = vmm_space_create();
    phys_addr_t f0 = PHYS_NULL, fresh = PHYS_NULL, f2 = PHYS_NULL;
    uint8_t *p0 = test_page(&f0), *back = test_page(&fresh), *p2 = test_page(&f2);
    uint64_t h0 = 0, v0 = 0, h1 = 0, h2 = 0, v2 = 0;
    int parked0 = -1, unparked = -1, parked1 = -1, parked2 = -1;
    enum vmm_park_state st0 = VMM_NOT_PARKED, st2 = VMM_NOT_PARKED;
    bool intact = false;
    size_t frames = 0, freed_handles = 0;
    if (space != NULL && p0 != NULL && back != NULL && p2 != NULL) {
        text_page(p0, 47);
        text_page(p2, 48);
        memcpy(copy, p0, PAGE_SIZE);
        /* 1: parked, read back, brought back into `fresh`. */
        if (vmm_map_page(space, PARK_VA, f0, flags) == 0) {
            parked0 = park_with_generation(space, PARK_VA, f0, high, &h0);
            if (parked0 == 0)
                f0 = PHYS_NULL;         /* freed by the park */
            else
                vmm_unmap_page(space, PARK_VA, NULL);   /* f0 freed below */
        }
        if (parked0 == 0) {
            st0 = vmm_park_state(space, PARK_VA, &v0);
            unparked = vmm_unpark_compressed(space, PARK_VA, h0, fresh, flags, compressed_load);
            if (unparked == 0) {
                compressed_free(h0);
                intact = memcmp(back, copy, PAGE_SIZE) == 0;
                /* 2: parked again (`fresh` is mapped there now), freed by
                 * an unmap. */
                parked1 = park_with_generation(space, PARK_VA, fresh, high + 1, &h1);
                fresh = PHYS_NULL;      /* freed by the park, or (mapped) by the unmap */
                vmm_unmap_range_counted(space, PARK_VA, 1, count_frame, &frames,
                                        &freed_handles);
            }
        }
        /* 3: parked with the top generation, freed by the teardown. */
        if (vmm_map_page(space, PARK_VA + PAGE_SIZE, f2, flags) == 0) {
            parked2 = park_with_generation(space, PARK_VA + PAGE_SIZE, f2,
                                           COMPRESSED_GEN_MAX, &h2);
            if (parked2 == 0)
                st2 = vmm_park_state(space, PARK_VA + PAGE_SIZE, &v2);
            f2 = PHYS_NULL;             /* freed by the park or the teardown */
        }
    }
    if (space != NULL)
        vmm_space_destroy(space);
    if (f0 != PHYS_NULL && p0 != NULL)
        pmm_free_page(f0);
    if (fresh != PHYS_NULL && back != NULL && unparked != 0)
        pmm_free_page(fresh);
    if (f2 != PHYS_NULL && p2 != NULL)
        pmm_free_page(f2);
    compressed_get_stats(&after);
    KCHECK(space != NULL);
    KCHECK_EQ(parked0, 0);
    KCHECK_EQ(HANDLE_GEN(h0), high);
    KCHECK(h0 >> 50);                   /* the top handle bit: PTE bit 62 */
    KCHECK_EQ(st0, VMM_PARKED_COMPRESSED);
    KCHECK_EQ(v0, h0);
    KCHECK_EQ(unparked, 0);
    KCHECK(intact);
    KCHECK_EQ(parked1, 0);
    KCHECK_EQ(frames, 0);
    KCHECK_EQ(freed_handles, 1);
    KCHECK_EQ(parked2, 0);
    KCHECK_EQ(st2, VMM_PARKED_COMPRESSED);
    KCHECK_EQ(v2, h2);
    KCHECK_EQ(h2 >> COMPRESSED_GEN_SHIFT, COMPRESSED_GEN_MAX);
    KCHECK_EQ(after.pages, before.pages);
    KCHECK_EQ(after.pool_pages, before.pool_pages);
}

/* A real program compressed while new pool pages start at a high
 * generation: its parked entries hold handles with the top bits set, and
 * it finds every page as it left it through the fault path. */
KTEST(a_program_compressed_with_high_generation_handles_keeps_its_memory)
{
    struct compressed_stats before, after;
    compressed_get_stats(&before);
    const uint32_t floor = COMPRESSED_GEN_MAX - 64;
    struct cold_run run = { 0 };
    cold_start(&run, "64");
    size_t compressed = 0, high = 0;
    if (run.ready) {
        compressed_generation_floor_for_tests(floor);
        process_compress_cold(run.p, SIZE_MAX, false);
        thread_sleep_ms(PROCESS_COLD_MS + 50);
        process_compress_cold(run.p, SIZE_MAX, false);
        compressed_generation_floor_for_tests(0);
        compressed = __atomic_load_n(&run.p->compressed_pages, __ATOMIC_RELAXED);
        for (size_t i = 0; i < 64; i++) {
            uint64_t h;
            if (vmm_park_state(run.p->space, run.buffer + i * PAGE_SIZE, &h) ==
                    VMM_PARKED_COMPRESSED && h != COMPRESSED_ZERO)
                high += HANDLE_GEN(h) >= floor;
        }
    }
    int code = cold_finish(&run);
    compressed_get_stats(&after);
    KCHECK(run.ready);
    KCHECK(compressed > 0);
    KCHECK(high > 0);
    KCHECK_EQ(code, 0);                 /* every page came back intact */
    KCHECK_EQ(after.pages, before.pages);
    KCHECK_EQ(after.pool_pages, before.pool_pages);
}
