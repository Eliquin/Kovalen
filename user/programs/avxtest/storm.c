/*
 * storm.c - `avxtest storm`: every thread's vector registers, MXCSR and x87
 * control word kept through rapid moves between processors, preemption,
 * sleeps, signals that arrive anywhere, and threads ending and starting
 * all the while (PLAN.md K1736 and K1737; the outside reviews' ARCH-04
 * and SCHED-05).
 *
 *   avxtest storm THREADS MS [churn] [hold]
 *
 * WHY A MODE OF ITS OWN
 * avxtest's other thread and signal checks need AVX2, which QEMU's default
 * processor (the plain test runs') does not have: there they are skipped,
 * and only fputest (one SSE register, one thread per program, yields) was
 * left. This runs on every x86-64 processor: SSE's xmm0-15 always, all of
 * ymm0-15 when AVX2 may be used. And it puts the pressures together:
 *
 *   - THREADS workers (more than the processors), each with registers no
 *     other thread has in any round, and its OWN MXCSR (rounding mode,
 *     flush to zero) and x87 precision - state that stays for the thread's
 *     whole life, so a restore of another thread's image, or of an older
 *     image of its own, shows;
 *   - each round holds the registers inside one asm statement across a
 *     yield, a 1 ms sleep (the processor idles, the thread wakes wherever
 *     there is room: a move) or a long loop (preempted, stolen by another
 *     processor);
 *   - a sender thread signals the workers one after the other every
 *     millisecond, so handlers run in the middle of the loops and on the
 *     way out of the system calls. Each handler checks it started clean
 *     (zeroed registers, MXCSR 0x1F80, x87 control word 0x37F), that the
 *     frame's image holds ITS thread's MXCSR and control word, then
 *     scribbles over every register: the return must put all of it back;
 *   - with `churn`, every worker ends after a few dozen rounds - often
 *     just after a move, with its registers live on the processor - and a
 *     new one with new registers and control words takes its place: the
 *     kernel must free the dead thread's state off its processor and never
 *     hand its registers (or an older thread's) to the newcomer;
 *   - with `hold`, it never ends by itself: the kernel test kills it in
 *     the middle (every thread torn down while moving).
 *
 * Exit code 0 when every round of every thread came back intact and the
 * sender's signals were handled; the kernel tests (fpu_test.c) also check
 * that threads were moved with their registers (fpu_migration_restores)
 * and that nothing of the ended threads stays behind.
 */
#include "avxtest.h"

#define STORM_MAX_THREADS 16
#define XMM_BYTES (16 * 16)

/* The SSE registers: load, the thing that might lose them, store - all in
 * one asm statement, so the compiler can't touch them in between. */
#define XLOAD_ALL(in)                                                          \
    "movdqu   0(" in "), %%xmm0\n\t"  "movdqu  16(" in "), %%xmm1\n\t"         \
    "movdqu  32(" in "), %%xmm2\n\t"  "movdqu  48(" in "), %%xmm3\n\t"         \
    "movdqu  64(" in "), %%xmm4\n\t"  "movdqu  80(" in "), %%xmm5\n\t"         \
    "movdqu  96(" in "), %%xmm6\n\t"  "movdqu 112(" in "), %%xmm7\n\t"         \
    "movdqu 128(" in "), %%xmm8\n\t"  "movdqu 144(" in "), %%xmm9\n\t"         \
    "movdqu 160(" in "), %%xmm10\n\t" "movdqu 176(" in "), %%xmm11\n\t"        \
    "movdqu 192(" in "), %%xmm12\n\t" "movdqu 208(" in "), %%xmm13\n\t"        \
    "movdqu 224(" in "), %%xmm14\n\t" "movdqu 240(" in "), %%xmm15\n\t"
#define XSTORE_ALL(out)                                                        \
    "movdqu %%xmm0,    0(" out ")\n\t" "movdqu %%xmm1,   16(" out ")\n\t"      \
    "movdqu %%xmm2,   32(" out ")\n\t" "movdqu %%xmm3,   48(" out ")\n\t"      \
    "movdqu %%xmm4,   64(" out ")\n\t" "movdqu %%xmm5,   80(" out ")\n\t"      \
    "movdqu %%xmm6,   96(" out ")\n\t" "movdqu %%xmm7,  112(" out ")\n\t"      \
    "movdqu %%xmm8,  128(" out ")\n\t" "movdqu %%xmm9,  144(" out ")\n\t"      \
    "movdqu %%xmm10, 160(" out ")\n\t" "movdqu %%xmm11, 176(" out ")\n\t"      \
    "movdqu %%xmm12, 192(" out ")\n\t" "movdqu %%xmm13, 208(" out ")\n\t"      \
    "movdqu %%xmm14, 224(" out ")\n\t" "movdqu %%xmm15, 240(" out ")\n\t"
#define XMM_CLOBBERS                                                        \
    "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",   \
    "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"

static int64_t xmm_hold_call(const uint8_t *in, uint8_t *out, int64_t number, int64_t a1)
{
    register int64_t r10 __asm__("r10") = 0;
    register int64_t r8 __asm__("r8") = 0;
    int64_t a2 = 0, a3 = 0;
    __asm__ volatile (XLOAD_ALL("%[in]")
                      "syscall\n\t"
                      XSTORE_ALL("%[out]")
                      : "+a"(number), "+D"(a1), "+S"(a2), "+d"(a3), "+r"(r10), "+r"(r8)
                      : [in] "r"(in), [out] "r"(out)
                      : "rcx", "r11", "memory", "cc", XMM_CLOBBERS);
    return number;
}

static void xmm_hold_spin(const uint8_t *in, uint8_t *out, uint64_t iterations)
{
    __asm__ volatile (XLOAD_ALL("%[in]")
                      "1: dec %[n]\n\t"
                      "jnz 1b\n\t"
                      XSTORE_ALL("%[out]")
                      : [n] "+r"(iterations)
                      : [in] "r"(in), [out] "r"(out)
                      : "memory", "cc", XMM_CLOBBERS);
}

static void xmm_snapshot(uint8_t *out)
{
    __asm__ volatile (XSTORE_ALL("%[out]") : : [out] "r"(out) : "memory");
}

static void xmm_scribble(uint8_t byte)
{
    static __thread uint8_t junk[XMM_BYTES];
    memset(junk, byte, sizeof junk);
    __asm__ volatile (XLOAD_ALL("%[in]") : : [in] "r"(junk) : "memory", XMM_CLOBBERS);
}

static uint32_t mxcsr_now(void)
{
    uint32_t m;
    __asm__ volatile ("stmxcsr %0" : "=m"(m));
    return m;
}

static uint16_t fcw_now(void)
{
    uint16_t c;
    __asm__ volatile ("fnstcw %0" : "=m"(c));
    return c;
}

static void set_control(uint32_t mxcsr, uint16_t fcw)
{
    __asm__ volatile ("ldmxcsr %0\n\t" "fldcw %1" : : "m"(mxcsr), "m"(fcw) : "memory");
}

/* ymm_pattern's formula, here: avx.c is built with -mavx2, so nothing in
 * it may run on a processor without AVX2 (the compiler vectorises it). */
static void storm_pattern(uint8_t *buffer, uint32_t seed, uint32_t round)
{
    for (int i = 0; i < YMM_BYTES; i++)
        buffer[i] = (uint8_t)(seed * 131u + round * 17u + (uint32_t)i * 7u + (seed >> 8) +
                              (uint32_t)(i >> 4) * 29u + 1u);
}

/* --------------------------------------------------------- the storm -- */

struct storm_worker {
    thread_t handle;
    volatile int64_t tid;               /* for the sender; 0 while none runs */
    uint32_t serial;                    /* its registers' seed: never reused */
    uint32_t mxcsr;                     /* this thread's, all its life */
    uint16_t fcw;
    bool ymm;
    uint32_t limit;                     /* rounds before it ends (0: never) */
    uint64_t rounds;
    volatile int done;
    volatile int problem;
    bool live;                          /* started and not joined yet */
};

static struct storm_worker workers[STORM_MAX_THREADS];
static volatile int storm_stop;
static volatile uint64_t storm_handled, storm_sent;
static volatile int storm_handler_problem;
static __thread struct storm_worker *storm_me;

/* MXCSR: rounding mode (bits 13-14) and flush-to-zero (15) by serial; the
 * x87 precision (bits 8-9: 24, 53, 64 bits) too. */
static void storm_controls(uint32_t serial, uint32_t *mxcsr, uint16_t *fcw)
{
    static const uint16_t fcws[3] = { 0x037F, 0x027F, 0x007F };
    *mxcsr = 0x1F80u | ((serial % 4) << 13) | (((serial / 4) & 1) << 15);
    *fcw = fcws[serial % 3];
}

static void storm_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig; (void)info;
    __atomic_add_fetch(&storm_handled, 1, __ATOMIC_RELAXED);
    struct storm_worker *me = storm_me;
    bool ymm = me != NULL && me->ymm;
    /* Clean at the start: nothing of the interrupted code's. */
    static __thread uint8_t entry[YMM_BYTES];
    if (ymm) {
        uint32_t m;
        uint16_t c;
        ymm_snapshot(entry, &m, &c);
    } else {
        xmm_snapshot(entry);
    }
    for (int i = 0; i < (ymm ? YMM_BYTES : XMM_BYTES); i++)
        if (entry[i] != 0) {
            storm_handler_problem = __LINE__;
            break;
        }
    if (mxcsr_now() != 0x1F80 || fcw_now() != 0x37F)
        storm_handler_problem = __LINE__;
    /* The frame holds the interrupted thread's OWN control state (fxsave
     * layout, which the XSAVE image starts with: FCW at 0, MXCSR at 24).
     * MXCSR's exception flags (bits 0-5) are sticky and may be set by
     * the thread's own work: the rest is compared. */
    if (me != NULL) {
        const uint8_t *image = (const uint8_t *)(uintptr_t)((uintptr_t)context +
                                                            offsetof(struct signal_context, fpu));
        uint16_t fcw;
        uint32_t mxcsr;
        memcpy(&fcw, image, sizeof fcw);
        memcpy(&mxcsr, image + 24, sizeof mxcsr);
        if ((mxcsr & ~0x3Fu) != (me->mxcsr & ~0x3Fu) || fcw != me->fcw)
            storm_handler_problem = __LINE__;
    } else {
        storm_handler_problem = __LINE__;   /* only workers are signalled */
    }
    /* Then a mess: the return must put everything back. */
    if (ymm)
        avx_scribble(0x5A);
    else
        xmm_scribble(0x5A);
    set_control(0x7F80u | 0x8040u, 0x27F);  /* toward zero, FZ + DAZ; 53 bits */
}

static int storm_worker_main(void *argument)
{
    struct storm_worker *w = argument;
    storm_me = w;
    set_control(w->mxcsr, w->fcw);
    w->tid = thread_self();
    static __thread uint8_t in[YMM_BYTES], out[YMM_BYTES];
    size_t bytes = w->ymm ? YMM_BYTES : XMM_BYTES;
    for (uint32_t round = 0; !storm_stop && (w->limit == 0 || round < w->limit); round++) {
        storm_pattern(in, 0x100u + w->serial, round);
        memset(out, 0, sizeof out);
        uint32_t op = round % 4;
        uint64_t spins = 20000u + (round % 7) * 10000u;
        if (w->ymm) {
            switch (op) {
            case 0: ymm_hold_call(in, out, SYS_YIELD, 0, 0, 0); break;
            case 1: ymm_hold_call(in, out, SYS_SLEEP, 1, 0, 0); break;
            default: ymm_hold_spin(in, out, spins); break;
            }
        } else {
            switch (op) {
            case 0: xmm_hold_call(in, out, SYS_YIELD, 0); break;
            case 1: xmm_hold_call(in, out, SYS_SLEEP, 1); break;
            default: xmm_hold_spin(in, out, spins); break;
            }
        }
        if (memcmp(in, out, bytes) != 0) {
            size_t r = 0;
            while (in[r] == out[r])
                r++;
            size_t width = w->ymm ? 32 : 16;
            printf("avxtest: storm thread %u round %u: %s%lu byte %lu is 0x%02x, not 0x%02x\n",
                   w->serial, round, w->ymm ? "ymm" : "xmm", (unsigned long)(r / width),
                   (unsigned long)(r % width), out[r], in[r]);
            w->problem = __LINE__;
            break;
        }
        uint32_t m = mxcsr_now();
        uint16_t c = fcw_now();
        if ((m & ~0x3Fu) != (w->mxcsr & ~0x3Fu) || c != w->fcw) {
            printf("avxtest: storm thread %u round %u: MXCSR 0x%x / FCW 0x%x, not its own "
                   "0x%x / 0x%x\n", w->serial, round, m, c, w->mxcsr, w->fcw);
            w->problem = __LINE__;
            break;
        }
        w->rounds++;
    }
    /* The sender must not pick this thread any more: it is ending. (A
     * signal sent just before is still taken - or lost with the thread,
     * which the count below allows.) */
    w->tid = 0;
    w->done = 1;
    return w->problem != 0;
}

static int storm_sender(void *argument)
{
    uint32_t threads = (uint32_t)(uintptr_t)argument;
    for (uint32_t n = 0; !storm_stop; n++) {
        int64_t tid = workers[n % threads].tid;
        if (tid != 0 && signal_send_thread(tid, SIGUSR2) == 0)
            storm_sent++;
        sleep_ms(1);
    }
    return 0;
}

static uint32_t next_serial;

static bool storm_start(struct storm_worker *w, bool ymm, bool churn)
{
    memset(w, 0, sizeof *w);
    w->serial = next_serial++;
    storm_controls(w->serial, &w->mxcsr, &w->fcw);
    w->ymm = ymm;
    w->limit = churn ? 24u + (w->serial * 7u) % 40u : 0;
    w->live = thread_create(&w->handle, storm_worker_main, w) == 0;
    return w->live;
}

int storm_check(int threads, int milliseconds, bool ymm, bool churn, bool hold)
{
    if (threads < 1 || threads > STORM_MAX_THREADS || milliseconds < 100) {
        printf("avxtest: storm: THREADS 1-%d, MS at least 100\n", STORM_MAX_THREADS);
        return __LINE__;
    }
    storm_stop = 0;
    storm_handled = storm_sent = 0;
    storm_handler_problem = 0;
    next_serial = 0;
    if (signal_handle(SIGUSR2, storm_handler, 0) != 0)
        return __LINE__;
    int made = 0;
    for (int i = 0; i < threads && storm_start(&workers[i], ymm, churn); i++)
        made++;
    thread_t sender;
    bool sender_made = made == threads &&
                       thread_create(&sender, storm_sender, (void *)(uintptr_t)threads) == 0;
    int problem = 0;
    uint64_t rounds = 0, ended = 0;
    uint64_t end = uptime_ms() + (uint64_t)milliseconds;
    /* `hold`: until killed. Otherwise MS ms, replacing ended workers. */
    while (sender_made && problem == 0 && (hold || uptime_ms() < end)) {
        sleep_ms(1);
        for (int i = 0; churn && i < threads && problem == 0; i++) {
            if (!workers[i].done)
                continue;
            int code = -1;
            workers[i].live = false;
            if (thread_join(workers[i].handle, &code) != 0 || code != 0 ||
                workers[i].problem != 0)
                problem = workers[i].problem ? workers[i].problem : __LINE__;
            rounds += workers[i].rounds;
            ended++;
            if (problem == 0 && !storm_start(&workers[i], ymm, churn)) {
                printf("avxtest: storm: could not start a new worker\n");
                problem = __LINE__;
            }
        }
        for (int i = 0; !churn && i < threads; i++)
            if (workers[i].done && workers[i].problem != 0)
                problem = workers[i].problem;
    }
    storm_stop = 1;
    int code;
    if (sender_made)
        thread_join(sender, &code);
    for (int i = 0; i < made; i++) {
        if (!workers[i].live)
            continue;
        code = -1;
        thread_join(workers[i].handle, &code);
        if ((workers[i].problem != 0 || code != 0) && problem == 0)
            problem = workers[i].problem ? workers[i].problem : __LINE__;
        rounds += workers[i].rounds;
    }
    signal_default(SIGUSR2);
    set_control(0x1F80, 0x37F);
    printf("avxtest: storm: %d threads (%s)%s, %lu rounds, %lu threads ended and replaced, "
           "%lu signals sent, %lu handled\n", made, ymm ? "ymm0-15" : "xmm0-15",
           churn ? " churning" : "", (unsigned long)rounds, (unsigned long)ended,
           (unsigned long)storm_sent, (unsigned long)storm_handled);
    if (made != threads || !sender_made) {
        printf("avxtest: storm: could not start every thread\n");
        return __LINE__;
    }
    if (problem != 0)
        return problem;
    if (storm_handler_problem != 0) {
        printf("avxtest: storm: a handler found something wrong (line %d)\n",
               storm_handler_problem);
        return storm_handler_problem;
    }
    /* The pressure was there: the signals reached handlers (most of them;
     * one sent to a thread that was just ending is lost with it), each
     * thread went round many times, and with churn threads did end. */
    if (storm_handled < (uint64_t)threads * 10 || storm_handled * 2 < storm_sent) {
        printf("avxtest: storm: too few signals handled\n");
        return __LINE__;
    }
    if (rounds < (uint64_t)threads * 20) {
        printf("avxtest: storm: too few rounds\n");
        return __LINE__;
    }
    if (churn && ended < (uint64_t)threads) {
        printf("avxtest: storm: too few threads ended\n");
        return __LINE__;
    }
    return 0;
}
