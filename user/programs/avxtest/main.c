/*
 * avxtest - AVX/AVX2 in user programs (PLAN.md K215): the kernel turns on
 * XSAVE and saves every thread's full vector state (arch/x86_64/fpu.c).
 * The kernel tests run it (src/arch/x86_64/fpu_test.c); it can also be
 * run by hand. Exit code 0 = every check passed.
 *
 *   avxtest [xsave|fxsave] [threads N] [rounds N]
 *       The checks. With "xsave" the kernel says programs must have AVX2
 *       (fails if they don't); with "fxsave" that they must not (an AVX
 *       instruction must then end a program with an invalid-opcode crash).
 *       Without AVX2 the AVX checks are skipped, the rest still runs:
 *         - AVX2 arithmetic gives the right numbers
 *         - N threads (default 4) each keep their own ymm0-15 through
 *           yields, sleeps and long loops (preempted, moved between
 *           processors) - nothing leaks between them
 *         - a signal handler starts clean, finds the full state in its
 *           frame, scribbles over every register; the interrupted code
 *           gets its own back (at a system call and by interrupt)
 *         - a new thread and a new program start clean: upper halves
 *           zero, MXCSR 0x1F80, x87 control word 0x37F (Kovalen has no
 *           fork or exec: SYS_SPAWN is both)
 *         - a handler that damages its frame's FPU image ends only its
 *           own program (each kind of damage in a child: badframe)
 *
 * Helper modes, started by the checks as child programs:
 *   clean          check the registers it started with
 *   badframe KIND  damage the FPU image of a signal frame: must be ended
 *   ud             execute one AVX instruction
 *
 * And, started by the kernel tests on their own (storm.c):
 *   storm THREADS MS [churn] [hold]
 *                  registers, MXCSR and x87 control word per thread
 *                  through moves, preemption, sleeps, signals anywhere and
 *                  (churn) threads ending all the while; xmm0-15 on every
 *                  processor, ymm0-15 with AVX2
 *
 * main.c runs on any processor; avx.c (built with -mavx2) only once
 * CPUID and XCR0 say AVX2 may be used.
 */
#include "avxtest.h"

static int failures;

#define CHECK(condition)                                                    \
    do {                                                                    \
        if (!(condition)) {                                                 \
            printf("avxtest: FAILED line %d: %s\n", __LINE__, #condition);  \
            failures++;                                                     \
        }                                                                   \
    } while (0)

static void cpuid2(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    __asm__ volatile ("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                      : "a"(leaf), "c"(sub));
}

/* The program-visible answer: may this program use AVX2? (CPUID's AVX and
 * AVX2 bits, OSXSAVE - the kernel set CR4.OSXSAVE - and XCR0 with the SSE
 * and AVX components: what any program or library must check.) */
static bool osxsave;
static uint64_t xcr0;

static bool avx2_usable(void)
{
    uint32_t r[4];
    cpuid2(0, 0, r);
    uint32_t max = r[0];
    cpuid2(1, 0, r);
    osxsave = (r[2] & (1u << 27)) != 0;
    bool avx = (r[2] & (1u << 28)) != 0;
    if (!osxsave)
        return false;
    uint32_t low, high;
    __asm__ volatile ("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    xcr0 = ((uint64_t)high << 32) | low;
    if (!avx || (xcr0 & 6) != 6 || max < 7)
        return false;
    cpuid2(7, 0, r);
    return (r[1] & (1u << 5)) != 0;
}

/* ------------------------------------------------- damaged frames -- */

static const char *const kinds[] = {
    "mxcsr",            /* control: reserved MXCSR bits are cut, it lives */
    "size", "magic", "format", "features", "reserved",  /* the description */
    "bv-reserved", "bv-disabled", "xcomp", "header",    /* the XSAVE header */
};
#define KIND_COUNT (sizeof kinds / sizeof kinds[0])
#define FIRST_XSAVE_KIND 6

static int damage_kind = -1;

static void damaging_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig; (void)info;
    uint8_t *image = (uint8_t *)(uintptr_t)((uintptr_t)context + offsetof(struct signal_context, fpu));
    struct signal_fpu_info fi;
    memcpy(&fi, image + SIGNAL_FPU_INFO_OFFSET, sizeof fi);
    uint64_t v;
    switch (damage_kind) {
    case 0: { uint32_t m = 0xFFFF1F80u; memcpy(image + 24, &m, 4); break; }
    case 1: fi.size += 64; break;
    case 2: fi.magic = 0; break;
    case 3: fi.format ^= 1; break;
    case 4: fi.features |= 1ull << 62; break;
    case 5: fi.reserved[3] = 1; break;
    case 6:                                     /* bit 63 of XSTATE_BV */
        memcpy(&v, image + 512, 8); v |= 1ull << 63; memcpy(image + 512, &v, 8); break;
    case 7:                                     /* a component not in XCR0 */
        memcpy(&v, image + 512, 8);
        for (int bit = 3; bit < 63; bit++)
            if (!(fi.features & (1ull << bit))) {
                v |= 1ull << bit;
                break;
            }
        memcpy(image + 512, &v, 8);
        break;
    case 8:                                     /* XCOMP_BV: the compacted form */
        v = (1ull << 63) | fi.features; memcpy(image + 520, &v, 8); break;
    case 9:                                     /* a reserved header byte */
        image[512 + 40] = 1; break;
    }
    memcpy(image + SIGNAL_FPU_INFO_OFFSET, &fi, sizeof fi);
}

static int bad_frame(const char *kind)
{
    damage_kind = -1;
    for (size_t i = 0; i < KIND_COUNT; i++)
        if (strcmp(kind, kinds[i]) == 0)
            damage_kind = (int)i;
    if (damage_kind < 0)
        return 100;
    if (damage_kind >= FIRST_XSAVE_KIND && !osxsave)
        return 77;                      /* no XSAVE header to damage */
    if (signal_handle(SIGUSR1, damaging_handler, 0) != 0)
        return 101;
    signal_send(getpid(), SIGUSR1);
    /* Only the control kind comes back here. */
    uint32_t mxcsr;
    __asm__ volatile ("stmxcsr %0" : "=m"(mxcsr));
    if (damage_kind == 0 && mxcsr == 0x1F80)
        return 0;
    return 102;
}

static void check_bad_frames(void)
{
    for (size_t i = 0; i < KIND_COUNT; i++) {
        if (i >= FIRST_XSAVE_KIND && !osxsave)
            continue;
        const char *argv[] = { "avxtest", "badframe", kinds[i] };
        int64_t pid = spawn("avxtest", argv, 3);
        CHECK(pid > 0);
        if (pid <= 0)
            continue;
        int code = 12345;
        CHECK(wait_child(pid, &code) >= 0);
        int want = i == 0 ? 0 : EXIT_SIGNALED(SIGSEGV);
        if (code != want) {
            printf("avxtest: damaged frame '%s': exit code %d, not %d\n", kinds[i], code, want);
            failures++;
        }
    }
}

/* -------------------------------------------------------- the checks -- */

static int64_t option(int argc, char **argv, const char *name, int64_t fallback)
{
    for (int i = 1; i + 1 < argc; i++) {
        int64_t value;
        if (strcmp(argv[i], name) == 0 && parse_int(argv[i + 1], &value))
            return value;
    }
    return fallback;
}

static bool has_word(int argc, char **argv, const char *word)
{
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], word) == 0)
            return true;
    return false;
}

int main(int argc, char **argv)
{
    bool avx2 = avx2_usable();
    if (argc > 1 && strcmp(argv[1], "clean") == 0)
        return avx2 ? avx_started_clean() : 0;
    if (argc > 2 && strcmp(argv[1], "badframe") == 0)
        return bad_frame(argv[2]);
    if (argc > 1 && strcmp(argv[1], "ud") == 0)
        return avx_execute_one();
    if (argc > 3 && strcmp(argv[1], "storm") == 0) {
        int64_t threads, ms;
        if (!parse_int(argv[2], &threads) || !parse_int(argv[3], &ms))
            return 100;
        int problem = storm_check((int)threads, (int)ms, avx2, has_word(argc, argv, "churn"),
                                  has_word(argc, argv, "hold"));
        if (problem == 0)
            printf("avxtest: storm ok\n");
        else
            printf("avxtest: storm FAILED (line %d)\n", problem);
        return problem == 0 ? 0 : 1;
    }

    int threads = (int)option(argc, argv, "threads", 4);
    int rounds = (int)option(argc, argv, "rounds", 200);
    printf("avxtest: OSXSAVE %s, XCR0 0x%lx, AVX2 %s\n", osxsave ? "on" : "off",
           (unsigned long)xcr0, avx2 ? "usable" : "not usable");
    if (has_word(argc, argv, "xsave"))
        CHECK(avx2 && osxsave);
    if (has_word(argc, argv, "fxsave")) {
        CHECK(!osxsave && !avx2);
        /* AVX without the kernel's say-so: an invalid-opcode crash of
         * that program only. */
        const char *ud[] = { "avxtest", "ud" };
        int64_t pid = spawn("avxtest", ud, 2);
        int code = 0;
        CHECK(pid > 0 && wait_child(pid, &code) >= 0);
        CHECK(code == EXIT_CRASHED(EXCEPTION_INVALID_OPCODE));
    }

    if (avx2) {
        CHECK(avx_compute_check() == 0);
        CHECK(avx_threads_check(threads, rounds) == 0);
        CHECK(avx_signal_check() == 0);
        CHECK(avx_async_signal_check(40) == 0);
        CHECK(avx_new_thread_is_clean() == 0);
        CHECK(avx_spawn_is_clean() == 0);
    } else {
        printf("avxtest: no AVX2 for programs here: the AVX checks are skipped\n");
    }
    check_bad_frames();

    if (failures == 0)
        printf("avxtest: ok\n");
    return failures == 0 ? 0 : 1;
}
