/*
 * fpu_test.c - the programs' FPU/vector registers with XSAVE (fpu.c,
 * PLAN.md K215).
 *
 * The program-side checks are in user/programs/avxtest (AVX2 code, threads
 * on several processors, signals, clean starts, damaged signal frames).
 * These tests check from the kernel side what a program can't see: XCR0
 * and CR4 on every processor against CPUID, the save areas, the checks on
 * a program's FPU image, the restore that must not crash the kernel even
 * when handed a bad image, and that the memory comes back.
 *
 * Run them with AVX: TEST_CPU=max make test-one KTEST=fpu (QEMU's software
 * CPU "max" has XSAVE and AVX2); the plain run's qemu64 has no XSAVE and
 * tests the fxsave fallback, as does KTEST_CMDLINE=noxsave.
 */
#include "test/ktest.h"
#include "arch/x86_64/fpu.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/cpu_info.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "boot/boot_info.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "sched/preempt.h"
#include "mm/kheap.h"
#include "mm/leakcheck.h"
#include "drivers/timer.h"
#include "net/inet.h"
#include "abi/signal.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"

static int run_as_user(const char *const *argv, size_t argc)
{
    struct cred user = CRED_USER;
    struct process *p;
    if (process_spawn_as(argv[0], argv, argc, NULL, "/", 0, &user, &p) < 0)
        return -99998;
    int code = -99999;
    if (process_wait(p, &code, false, timer_deadline_ms(300000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(p);
    return code;
}

static const char *mode_word(void)
{
    return fpu_xsave_enabled() ? "xsave" : "fxsave";
}

static uint32_t online_count(void)
{
    uint32_t n = 0;
    for (uint64_t online = smp_online_cpus(); online != 0; online &= online - 1)
        n++;
    return n;
}

/* The outside review of src/arch: a further CPU checks it can use the
 * boot CPU's choice before XSETBV (which would fault on a CPU without a
 * component), and is refused cleanly, with the reason, when it can't. */
KTEST(a_cpu_that_cannot_use_the_boot_cpus_fpu_choice_is_refused)
{
    const uint64_t x = XFEATURE_X87 | XFEATURE_SSE, xa = x | XFEATURE_AVX;
    /* fxsave: every CPU fits. */
    KCHECK(fpu_cpu_mismatch(FPU_MODE_FXSAVE, 0, 512, false, 0, false, 0) == NULL);
    /* The same CPU: fits. */
    KCHECK(fpu_cpu_mismatch(FPU_MODE_XSAVEOPT, xa, 832, true, xa, true, 832) == NULL);
    KCHECK(fpu_cpu_mismatch(FPU_MODE_XSAVE, x, 576, true, xa, false, 576) == NULL);
    /* No XSAVE at all. */
    KCHECK(fpu_cpu_mismatch(FPU_MODE_XSAVE, x, 576, false, 0, false, 0) != NULL);
    /* A component missing (AVX on the boot CPU, not on this one). */
    KCHECK(fpu_cpu_mismatch(FPU_MODE_XSAVE, xa, 832, true, x, true, 576) != NULL);
    /* No XSAVEOPT when the boot CPU uses it. */
    KCHECK(fpu_cpu_mismatch(FPU_MODE_XSAVEOPT, xa, 832, true, xa, false, 832) != NULL);
    /* A larger save area than every thread's. */
    KCHECK(fpu_cpu_mismatch(FPU_MODE_XSAVE, xa, 832, true, xa, false, 896) != NULL);
    /* And this CPU passes it (it is online, so it did). It writes CR4 and
     * XCR0 back as they are: on one CPU, so preemption off. */
    preempt_disable();
    const char *why = fpu_check_this_cpu();
    preempt_enable();
    KCHECK(why == NULL);
}

KTEST(fpu_xsave_matches_the_processor_on_every_cpu)
{
    uint32_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    bool has_xsave = (c & (1u << 26)) != 0;
    bool noxsave = boot_cmdline_has("noxsave");
    KCHECK_EQ(fpu_xsave_enabled(), has_xsave && !noxsave);
    /* CPUID's OSXSAVE mirrors this CPU's CR4.OSXSAVE: what programs see. */
    KCHECK_EQ((c & (1u << 27)) != 0, fpu_xsave_enabled());
    uint64_t online = smp_online_cpus();
    for (uint32_t i = 0; i < 64; i++)
        if (online & (1ull << i)) {
            struct cpu *other = cpu_at(i);
            KCHECK(other != NULL);
            KCHECK_EQ((other->cr4 & CR4_OSXSAVE) != 0, fpu_xsave_enabled());
            KCHECK((other->cr4 & CR4_OSFXSR) != 0);
        }
    if (!fpu_xsave_enabled()) {
        KCHECK_EQ(fpu_xcr0(), 0);
        KCHECK_EQ(fpu_state_size(), FPU_LEGACY_SIZE);
        KCHECK_EQ(fpu_mode(), FPU_MODE_FXSAVE);
        KCHECK(fpu_xsave_off_reason()[0] != '\0');
        if (has_xsave)
            KCHECK(strstr(fpu_xsave_off_reason(), "noxsave") != NULL);
        return;
    }
    KCHECK_EQ(xgetbv(0), fpu_xcr0());
    cpuid_count(0xD, 0, &a, &b, &c, &d);
    uint64_t supported = ((uint64_t)d << 32) | a;
    uint64_t x = fpu_xcr0();
    KCHECK_EQ(x & (XFEATURE_X87 | XFEATURE_SSE), XFEATURE_X87 | XFEATURE_SSE);
    KCHECK_EQ(x & ~supported, 0);
    KCHECK_EQ((x & XFEATURE_AVX) != 0, (supported & XFEATURE_AVX) != 0);
    /* AVX-512: all three components or none; nothing else (no MPX, PKRU,
     * AMX: not saved, so not enabled). */
    KCHECK((x & XFEATURE_AVX512) == 0 || (x & XFEATURE_AVX512) == XFEATURE_AVX512);
    KCHECK_EQ(x & ~(XFEATURE_X87 | XFEATURE_SSE | XFEATURE_AVX | XFEATURE_AVX512), 0);
    /* EBX: the size for the XCR0 in force. */
    KCHECK_EQ(fpu_state_size(), (b + 63) & ~63u);
    KCHECK(fpu_state_size() >= FPU_LEGACY_SIZE + FPU_XSAVE_HEADER_SIZE);
    if (x & XFEATURE_AVX)
        KCHECK(fpu_state_size() >= 832);
    cpuid_count(0xD, 1, &a, &b, &c, &d);
    KCHECK_EQ(fpu_mode(), (a & 1) ? FPU_MODE_XSAVEOPT : FPU_MODE_XSAVE);
    KCHECK(fpu_state_cost() >= fpu_state_size());
}

KTEST(fpu_save_areas_are_aligned_clean_and_given_back)
{
    struct kheap_stats before, after;
    kheap_get_stats(&before);
    enum { COUNT = 8 };
    void *raw[COUNT];
    for (int i = 0; i < COUNT; i++) {
        uint8_t *area = fpu_state_alloc(&raw[i]);
        KCHECK(area != NULL);
        KCHECK_EQ((uintptr_t)area & (fpu_xsave_enabled() ? 63 : 15), 0);
        KCHECK((uint8_t *)area + fpu_state_size() <= (uint8_t *)raw[i] + ksize(raw[i]));
        uint16_t fcw;
        uint32_t mxcsr;
        memcpy(&fcw, area, 2);
        memcpy(&mxcsr, area + 24, 4);
        KCHECK_EQ(fcw, 0x37F);
        KCHECK_EQ(mxcsr, 0x1F80);
        for (int r = 0; r < 16; r++)            /* xmm0-15 zero */
            for (int k = 0; k < 16; k++)
                KCHECK_EQ(area[160 + r * 16 + k], 0);
        if (fpu_xsave_enabled()) {
            uint64_t bv, comp;
            memcpy(&bv, area + FPU_XSAVE_HEADER, 8);
            memcpy(&comp, area + FPU_XSAVE_HEADER + 8, 8);
            KCHECK_EQ(bv & ~fpu_xcr0(), 0);
            KCHECK_EQ(comp, 0);
            for (size_t k = FPU_LEGACY_SIZE + FPU_XSAVE_HEADER_SIZE; k < fpu_state_size(); k++)
                KCHECK_EQ(area[k], 0);
        }
    }
    for (int i = 0; i < COUNT; i++)
        fpu_state_free(raw[i]);
    kheap_get_stats(&after);
    KCHECK(after.live_allocations <= before.live_allocations);
}

/* A copy of the clean image to damage, 64-byte aligned. */
static uint8_t *clean_copy(void **raw)
{
    return fpu_state_alloc(raw);
}

KTEST(fpu_a_programs_image_is_checked_before_it_is_loaded)
{
    void *raw = NULL;
    uint8_t *img = clean_copy(&raw);
    KCHECK(img != NULL);
    const char *why;
    size_t size = fpu_state_size();
    KCHECK_EQ(fpu_check_user_image(img, size, &why), 0);
    KCHECK_EQ(fpu_check_user_image(img, size + 64, &why), -EINVAL);
    /* Reserved MXCSR bits and a forged mask: cut, not refused. */
    uint32_t mxcsr = 0xFFFF1F80u, mask = 0xFFFFFFFFu;
    memcpy(img + 24, &mxcsr, 4);
    memcpy(img + 28, &mask, 4);
    KCHECK_EQ(fpu_check_user_image(img, size, &why), 0);
    memcpy(&mxcsr, img + 24, 4);
    memcpy(&mask, img + 28, 4);
    KCHECK_EQ(mxcsr & ~fpu_mxcsr_mask(), 0);
    KCHECK_EQ(mask, fpu_mxcsr_mask());
    if (fpu_xsave_enabled()) {
        uint64_t bv;
        memcpy(&bv, img + FPU_XSAVE_HEADER, 8);
        uint64_t bad[] = { bv | (1ull << 63), bv | (1ull << 9), bv | (1ull << 3) };
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            memcpy(img + FPU_XSAVE_HEADER, &bad[i], 8);
            KCHECK_EQ(fpu_check_user_image(img, size, &why), -EINVAL);
            KCHECK(strstr(why, "XSTATE_BV") != NULL);
        }
        memcpy(img + FPU_XSAVE_HEADER, &bv, 8);
        uint64_t comp = (1ull << 63) | fpu_xcr0();
        memcpy(img + FPU_XSAVE_HEADER + 8, &comp, 8);
        KCHECK_EQ(fpu_check_user_image(img, size, &why), -EINVAL);
        comp = 0;
        memcpy(img + FPU_XSAVE_HEADER + 8, &comp, 8);
        for (size_t k = 16; k < FPU_XSAVE_HEADER_SIZE; k += 8) {
            img[FPU_XSAVE_HEADER + k] = 0x01;
            KCHECK_EQ(fpu_check_user_image(img, size, &why), -EINVAL);
            img[FPU_XSAVE_HEADER + k] = 0;
        }
        KCHECK_EQ(fpu_check_user_image(img, size, &why), 0);
    }
    fpu_state_free(raw);
}

/* Defence in depth: should a bad image ever reach the restore, the #GP is
 * caught (exception table) and reported, the kernel goes on. The
 * registers here belong to some program thread: saved first, put back.
 * Static buffers, not heap blocks: a heap block loaded from and freed
 * could come back as a thread's area (fpu.c, THE XSAVEOPT RULE). */
KTEST(fpu_a_bad_image_that_reaches_the_restore_does_not_crash_the_kernel)
{
    static uint8_t saved[4096] __attribute__((aligned(64)));
    static uint8_t bad[4096] __attribute__((aligned(64)));
    KCHECK(fpu_state_size() <= sizeof saved);
    fpu_init_state(bad);
    int good, refused;
    preempt_disable();
    fpu_save(saved);
    good = fpu_restore_user(bad);                   /* the clean image */
    if (fpu_xsave_enabled()) {
        uint64_t comp = 1;                          /* XCOMP_BV without bit 63 */
        memcpy(bad + FPU_XSAVE_HEADER + 8, &comp, 8);
    } else {
        uint32_t mxcsr = 0xFFFF1F80u;               /* reserved MXCSR bits */
        memcpy(bad + 24, &mxcsr, 4);
    }
    refused = fpu_restore_user(bad);
    fpu_restore(saved);
    preempt_enable();
    KCHECK_EQ(good, 0);
    /* QEMU's software fxrstor doesn't check MXCSR (hardware does: audit 2
     * saw the #GP); its xrstor does check the header. */
    if (!fpu_xsave_enabled() && refused == 0 && cpu_info()->hypervisor)
        return;
    KCHECK_EQ(refused, -EFAULT);
}

KTEST(fpu_avxtest_passes)
{
    uint64_t migrated = fpu_migration_restores();
    /* Eight threads (avxtest's most: two per processor on 4), more than
     * the processors, so balancing and stealing move some of them while
     * their registers must follow.
     * (With 4 threads on 4 processors nothing ever has to move: once a
     * woken thread stopped being stolen off CPU 0 by chance - the G2 fix
     * that lets CPU 0 be woken - 2 runs in 10 saw no move at all.) A run
     * without a move proves nothing either way, so up to three are made. */
    const char *argv[] = { "avxtest", mode_word(), "threads", "8", "rounds", "200" };
    bool moved = false;
    for (int run = 0; run < 3 && !moved; run++) {
        KCHECK_EQ(run_as_user(argv, 6), 0);
        moved = online_count() <= 1 || fpu_migration_restores() > migrated;
    }
    KCHECK(moved);
}

KTEST(fpu_a_damaged_signal_frame_ends_only_its_program)
{
    static const char *const kinds[] = { "size", "magic", "format", "features", "reserved",
                                         "bv-reserved", "bv-disabled", "xcomp", "header" };
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        const char *argv[] = { "avxtest", "badframe", kinds[i] };
        int code = run_as_user(argv, 3);
        if (code == 77) {                   /* an XSAVE header kind, no XSAVE */
            KCHECK(!fpu_xsave_enabled() && i >= 5);
            continue;
        }
        KCHECK_EQ(code, EXIT_SIGNALED(SIGSEGV));
    }
    /* The control: a damaged MXCSR is cut, the program goes on. */
    const char *control[] = { "avxtest", "badframe", "mxcsr" };
    KCHECK_EQ(run_as_user(control, 3), 0);
    /* And the system is fine: another program computes correctly. */
    const char *fpu[] = { "fputest", "7" };
    KCHECK_EQ(run_as_user(fpu, 2), 0);
}

KTEST(fpu_avx_programs_give_back_all_kernel_memory)
{
    const char *argv[] = { "avxtest", mode_word(), "threads", "3", "rounds", "40" };
    struct mem_snapshot idle, before, after;
    tcp_end_time_wait_for_tests();
    mem_snapshot_now(&idle);
    KCHECK_EQ(run_as_user(argv, 6), 0);        /* warm-up: caches grow once */
    KCHECK(mem_settle(idle.threads, 10000, &before));
    for (int round = 0; round < 2; round++)
        KCHECK_EQ(run_as_user(argv, 6), 0);
    tcp_end_time_wait_for_tests();
    /* Apart from the block cache (leakcheck.h, 9.): avxtest's damaged-
     * image cases log a line each, and the log keeper writes it to the
     * system disk - a cache block or three more, for good, once the
     * cache is not full (K654: it gives clean blocks back under memory
     * pressure now, so it often isn't). */
    KCHECK(mem_settle_like_apart_from_disk_cache(&before, 10000, &after));
    KCHECK_EQ(after.threads, before.threads);
    KCHECK_EQ(mem_heap_apart_from_disk_cache(&after), mem_heap_apart_from_disk_cache(&before));
    KCHECK_EQ(mem_pages_apart_from_disk_cache(&after), mem_pages_apart_from_disk_cache(&before));
    KCHECK_EQ(after.empty_kernel_tables, 0);
}

/*
 * K1736 (the outside review's ARCH-04): `avxtest storm` - eight threads on
 * the processors, each with its own registers and its own MXCSR and x87
 * control word, held across yields, sleeps and long loops while a sender
 * signals them every millisecond (storm.c). Unlike the AVX2 checks above,
 * it runs on every processor (xmm0-15; ymm0-15 with AVX2), so the plain
 * test run's qemu64 checks moves and signals too. A run in which no
 * thread was moved proves less, so up to three are made.
 */
KTEST(fpu_storm_keeps_every_threads_registers_through_moves_and_signals)
{
    const char *argv[] = { "avxtest", "storm", "8", "2000" };
    uint64_t migrated = fpu_migration_restores();
    bool moved = false;
    for (int run = 0; run < 3 && !moved; run++) {
        KCHECK_EQ(run_as_user(argv, 4), 0);
        moved = online_count() <= 1 || fpu_migration_restores() > migrated;
    }
    kprintf("(%lu restores on another processor) ", fpu_migration_restores() - migrated);
    KCHECK(moved);
}

/*
 * K1737 (the outside review's SCHED-05): threads ending while they move
 * between processors with live registers. A churning storm (every worker
 * ends after a few dozen rounds, a new one takes its place: storm.c) must
 * pass - a newcomer never finds a dead thread's registers, nor its own
 * older ones - and then a storm is killed in the middle, every thread torn
 * down wherever it is. Afterwards nothing of them may stay: thread
 * descriptors (with their stacks, freed off-CPU by finish_switch), dead
 * threads waiting to be cleaned up, processes, FPU save areas (heap
 * objects), pages; and the next program's registers start clean
 * (fputest). (Per-CPU FPU ownership is a thread id, never a pointer, and
 * ids are never reused - sched.c, finish_switch - so a CPU still naming a
 * dead thread reloads for whoever comes next; a churning storm is where a
 * reused id or a kept owner would show.)
 */
KTEST(fpu_threads_ending_while_moved_leave_nothing_behind)
{
    const char *churn[] = { "avxtest", "storm", "8", "2000", "churn" };
    const char *hold[] = { "avxtest", "storm", "8", "100", "hold" };
    const char *fpu[] = { "fputest", "11" };
    struct mem_snapshot idle, before, after;
    tcp_end_time_wait_for_tests();
    mem_snapshot_now(&idle);
    KCHECK_EQ(run_as_user(churn, 5), 0);       /* warm-up: caches grow once */
    KCHECK(mem_settle(idle.threads, 10000, &before));
    size_t processes = process_count();
    uint64_t migrated = fpu_migration_restores();

    KCHECK_EQ(run_as_user(churn, 5), 0);

    /* Killed in the middle of a storm. */
    struct cred user = CRED_USER;
    struct process *p = NULL;
    int code = 0;
    KCHECK(process_spawn_as(hold[0], hold, 5, NULL, "/", 0, &user, &p) >= 0);
    thread_sleep_ms(800);
    /* Still storming (a hold storm never ends by itself): the wait times
     * out. */
    bool still_running = process_wait(p, &code, false, timer_ticks()) == -ETIMEDOUT;
    process_kill(p);
    int waited = process_wait(p, &code, false, timer_deadline_ms(20000));
    if (waited < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
    }
    process_release(p);

    tcp_end_time_wait_for_tests();
    bool settled = mem_settle_like_apart_from_disk_cache(&before, 10000, &after);
    uint64_t dead = sched_dead_threads();
    kprintf("(threads %lu -> %lu, heap %lu -> %lu, pages %lu -> %lu, %lu moves) ",
            before.threads, after.threads, mem_heap_apart_from_disk_cache(&before),
            mem_heap_apart_from_disk_cache(&after), mem_pages_apart_from_disk_cache(&before),
            mem_pages_apart_from_disk_cache(&after), fpu_migration_restores() - migrated);
    KCHECK(still_running);             /* it was killed, not ended */
    KCHECK(waited >= 0);
    KCHECK(settled);
    KCHECK_EQ(after.threads, before.threads);
    KCHECK_EQ(dead, 0);
    KCHECK_EQ(process_count(), processes);
    KCHECK_EQ(mem_heap_apart_from_disk_cache(&after), mem_heap_apart_from_disk_cache(&before));
    KCHECK_EQ(mem_pages_apart_from_disk_cache(&after), mem_pages_apart_from_disk_cache(&before));
    KCHECK(online_count() <= 1 || fpu_migration_restores() > migrated);
    KCHECK_EQ(run_as_user(fpu, 2), 0);
}
