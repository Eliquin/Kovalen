/*
 * avx.c - avxtest's AVX2 half, built with -mavx2 (GNUmakefile): the
 * compiler may put AVX instructions anywhere in this file, so nothing
 * here runs before main.c has checked that programs may use AVX2.
 *
 * The checks keep values in ymm0-15 inside ONE asm statement each - load,
 * then the thing that might lose them (a system call, a long loop that
 * gets preempted, moved to another processor or interrupted by a signal),
 * then store - so the compiler can't have touched them in between.
 */
#include "avxtest.h"

volatile int handler_problem;

#define FAIL_IF(condition)                                                  \
    do {                                                                    \
        if (condition) {                                                    \
            printf("avxtest: FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            return __LINE__;                                                \
        }                                                                   \
    } while (0)

/* ----------------------------------------------------------- helpers -- */

void ymm_pattern(uint8_t *buffer, uint32_t seed, uint32_t round)
{
    for (int i = 0; i < YMM_BYTES; i++)
        buffer[i] = (uint8_t)(seed * 131u + round * 17u + (uint32_t)i * 7u + (seed >> 8) +
                              (uint32_t)(i >> 4) * 29u + 1u);
}

#define LOAD_ALL(in)                                                        \
    "vmovdqu   0(" in "), %%ymm0\n\t"  "vmovdqu  32(" in "), %%ymm1\n\t"    \
    "vmovdqu  64(" in "), %%ymm2\n\t"  "vmovdqu  96(" in "), %%ymm3\n\t"    \
    "vmovdqu 128(" in "), %%ymm4\n\t"  "vmovdqu 160(" in "), %%ymm5\n\t"    \
    "vmovdqu 192(" in "), %%ymm6\n\t"  "vmovdqu 224(" in "), %%ymm7\n\t"    \
    "vmovdqu 256(" in "), %%ymm8\n\t"  "vmovdqu 288(" in "), %%ymm9\n\t"    \
    "vmovdqu 320(" in "), %%ymm10\n\t" "vmovdqu 352(" in "), %%ymm11\n\t"   \
    "vmovdqu 384(" in "), %%ymm12\n\t" "vmovdqu 416(" in "), %%ymm13\n\t"   \
    "vmovdqu 448(" in "), %%ymm14\n\t" "vmovdqu 480(" in "), %%ymm15\n\t"
#define STORE_ALL(out)                                                      \
    "vmovdqu %%ymm0,    0(" out ")\n\t" "vmovdqu %%ymm1,   32(" out ")\n\t" \
    "vmovdqu %%ymm2,   64(" out ")\n\t" "vmovdqu %%ymm3,   96(" out ")\n\t" \
    "vmovdqu %%ymm4,  128(" out ")\n\t" "vmovdqu %%ymm5,  160(" out ")\n\t" \
    "vmovdqu %%ymm6,  192(" out ")\n\t" "vmovdqu %%ymm7,  224(" out ")\n\t" \
    "vmovdqu %%ymm8,  256(" out ")\n\t" "vmovdqu %%ymm9,  288(" out ")\n\t" \
    "vmovdqu %%ymm10, 320(" out ")\n\t" "vmovdqu %%ymm11, 352(" out ")\n\t" \
    "vmovdqu %%ymm12, 384(" out ")\n\t" "vmovdqu %%ymm13, 416(" out ")\n\t" \
    "vmovdqu %%ymm14, 448(" out ")\n\t" "vmovdqu %%ymm15, 480(" out ")\n\t"
#define YMM_CLOBBERS                                                        \
    "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",   \
    "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"

int64_t ymm_hold_call(const uint8_t *in, uint8_t *out, int64_t number, int64_t a1, int64_t a2,
                      int64_t a3)
{
    register int64_t r10 __asm__("r10") = 0;
    register int64_t r8 __asm__("r8") = 0;
    __asm__ volatile (LOAD_ALL("%[in]")
                      "syscall\n\t"
                      STORE_ALL("%[out]")
                      : "+a"(number), "+D"(a1), "+S"(a2), "+d"(a3), "+r"(r10), "+r"(r8)
                      : [in] "r"(in), [out] "r"(out)
                      : "rcx", "r11", "memory", "cc", YMM_CLOBBERS);
    return number;
}

void ymm_hold_spin(const uint8_t *in, uint8_t *out, uint64_t iterations)
{
    __asm__ volatile (LOAD_ALL("%[in]")
                      "1: dec %[n]\n\t"
                      "jnz 1b\n\t"
                      STORE_ALL("%[out]")
                      : [n] "+r"(iterations)
                      : [in] "r"(in), [out] "r"(out)
                      : "memory", "cc", YMM_CLOBBERS);
}

void ymm_snapshot(uint8_t *out, uint32_t *mxcsr, uint16_t *fcw)
{
    __asm__ volatile (STORE_ALL("%[out]")
                      "stmxcsr %[m]\n\t"
                      "fnstcw %[c]\n\t"
                      : [m] "=m"(*mxcsr), [c] "=m"(*fcw)
                      : [out] "r"(out)
                      : "memory");
}

/* Set every ymm register to `byte` everywhere, and MXCSR / the x87
 * control word to something else than the default. */
static void ymm_scribble(uint8_t byte)
{
    static uint8_t junk[YMM_BYTES];
    memset(junk, byte, sizeof junk);
    uint32_t mxcsr = 0x7F80;            /* round toward zero */
    uint16_t fcw = 0x27F;               /* 53-bit precision */
    __asm__ volatile (LOAD_ALL("%[in]")
                      "ldmxcsr %[m]\n\t"
                      "fldcw %[c]\n\t"
                      : : [in] "r"(junk), [m] "m"(mxcsr), [c] "m"(fcw)
                      : "memory", YMM_CLOBBERS);
}

/* For storm.c (built without -mavx2): the same mess from a signal handler. */
void avx_scribble(uint8_t byte)
{
    ymm_scribble(byte);
}

static void fpu_defaults(void)
{
    uint32_t mxcsr = 0x1F80;
    uint16_t fcw = 0x37F;
    __asm__ volatile ("ldmxcsr %0\n\t" "fldcw %1" : : "m"(mxcsr), "m"(fcw));
}

/* The upper halves of all sixteen are zero (a clean start: whatever code
 * ran before used legacy SSE at most, which leaves them alone). */
static bool uppers_zero(const uint8_t *regs)
{
    for (int r = 0; r < YMM_COUNT; r++)
        for (int k = 16; k < 32; k++)
            if (regs[r * 32 + k] != 0)
                return false;
    return true;
}

/* ---------------------------------------------------- the arithmetic -- */

typedef int32_t v8si __attribute__((vector_size(32)));
typedef double  v4df __attribute__((vector_size(32)));

int avx_compute_check(void)
{
    static int32_t a[64] __attribute__((aligned(32))), b[64] __attribute__((aligned(32)));
    static int32_t vector[64] __attribute__((aligned(32)));
    for (int i = 0; i < 64; i++) {
        a[i] = i * 1234567 - 99;
        b[i] = (i ^ 0x55) * -77;
    }
    for (int i = 0; i < 64; i += 8) {
        v8si x = *(const v8si *)&a[i], y = *(const v8si *)&b[i];
        *(v8si *)&vector[i] = x * 3 + (y ^ x) - (y >> 2);
    }
    for (int i = 0; i < 64; i++) {
        volatile int32_t x = a[i], y = b[i];
        int32_t scalar = (int32_t)((uint32_t)x * 3u + (uint32_t)(y ^ x) - (uint32_t)(y >> 2));
        FAIL_IF(vector[i] != scalar);
    }
    /* vpermd: AVX2 proper (not in AVX). */
    v8si v = { 10, 11, 12, 13, 14, 15, 16, 17 }, order = { 7, 6, 5, 4, 3, 2, 1, 0 }, r;
    __asm__ ("vpermd %1, %2, %0" : "=x"(r) : "x"(v), "x"(order));
    for (int i = 0; i < 8; i++)
        FAIL_IF(r[i] != 17 - i);
    v4df d = { 1.5, 2.5, 3.5, 4.5 }, e = d * d + d;
    FAIL_IF(e[0] != 3.75 || e[3] != 24.75);
    return 0;
}

/* ------------------------------------------------------- the threads -- */

struct worker {
    thread_t handle;
    uint32_t seed;
    int      rounds;
    int      problem;
};

static int worker(void *argument)
{
    struct worker *w = argument;
    static __thread uint8_t in[YMM_BYTES], out[YMM_BYTES];
    for (int round = 0; round < w->rounds; round++) {
        ymm_pattern(in, w->seed, (uint32_t)round);
        memset(out, 0, sizeof out);
        switch (round % 4) {
        case 0: ymm_hold_call(in, out, SYS_YIELD, 0, 0, 0); break;
        case 1: ymm_hold_call(in, out, SYS_SLEEP, 1, 0, 0); break;
        case 2: ymm_hold_spin(in, out, 200000); break;
        default: ymm_hold_call(in, out, SYS_YIELD, 0, 0, 0); break;
        }
        if (memcmp(in, out, sizeof in) != 0) {
            int r = 0;
            while (in[r] == out[r])
                r++;
            printf("avxtest: thread %u round %d: ymm%d byte %d is 0x%02x, not 0x%02x\n",
                   w->seed, round, r / 32, r % 32, out[r], in[r]);
            w->problem = __LINE__;
            return 1;
        }
    }
    return 0;
}

int avx_threads_check(int threads, int rounds)
{
    struct worker workers[8];
    if (threads > 8)
        threads = 8;
    for (int i = 0; i < threads; i++) {
        workers[i].seed = (uint32_t)(i + 1) * 0x1111u;
        workers[i].rounds = rounds;
        workers[i].problem = 0;
        FAIL_IF(thread_create(&workers[i].handle, worker, &workers[i]) != 0);
    }
    int problem = 0;
    for (int i = 0; i < threads; i++) {
        int code = -1;
        FAIL_IF(thread_join(workers[i].handle, &code) != 0);
        if (code != 0 || workers[i].problem != 0)
            problem = workers[i].problem ? workers[i].problem : __LINE__;
    }
    return problem;
}

/* --------------------------------------------------------- the signals -- */

static uint8_t sync_in[YMM_BYTES], sync_out[YMM_BYTES];
static volatile int sync_handled;

/* Called at the system call's return with ymm0-15 = sync_in. */
static void clobbering_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig; (void)info;
    /* First: the handler starts clean (nothing of the program's). */
    static uint8_t entry[YMM_BYTES];
    uint32_t mxcsr;
    uint16_t fcw;
    ymm_snapshot(entry, &mxcsr, &fcw);
    sync_handled++;
    for (int i = 0; i < YMM_BYTES; i++)
        if (entry[i] != 0) {
            handler_problem = __LINE__;
            break;
        }
    if (mxcsr != 0x1F80 || fcw != 0x37F)
        handler_problem = __LINE__;

    /* The frame: the description, the alignment, the registers. */
    uint8_t *image = (uint8_t *)(uintptr_t)((uintptr_t)context + offsetof(struct signal_context, fpu));
    struct signal_fpu_info fi;
    memcpy(&fi, image + SIGNAL_FPU_INFO_OFFSET, sizeof fi);
    uint32_t low, high;
    __asm__ ("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    uint64_t xcr0 = ((uint64_t)high << 32) | low;
    if (fi.magic != SIGNAL_FPU_MAGIC || fi.format != SIGNAL_FPU_XSAVE || fi.features != xcr0 ||
        fi.size < 832 || (fi.size & 63) != 0)
        handler_problem = __LINE__;
    if (((uintptr_t)image & 63) != 0)
        handler_problem = __LINE__;
    uint64_t xstate_bv;
    memcpy(&xstate_bv, image + 512, 8);
    if (!(xstate_bv & 4))
        handler_problem = __LINE__;     /* the upper halves are not zero */
    for (int r = 0; r < YMM_COUNT; r++) {
        if (memcmp(image + 160 + r * 16, sync_in + r * 32, 16) != 0)      /* xmm_r */
            handler_problem = __LINE__;
        if (memcmp(image + 576 + r * 16, sync_in + r * 32 + 16, 16) != 0) /* its top */
            handler_problem = __LINE__;
    }
    /* Then make a mess: SIGNAL_RETURN must put everything back. */
    ymm_scribble(0xA5);
}

int avx_signal_check(void)
{
    FAIL_IF(signal_handle(SIGUSR1, clobbering_handler, 0) != 0);
    for (int round = 0; round < 20; round++) {
        ymm_pattern(sync_in, 0x5151, (uint32_t)round);
        memset(sync_out, 0, sizeof sync_out);
        int before = sync_handled;
        int64_t r = ymm_hold_call(sync_in, sync_out, SYS_SIGNAL, SIGNAL_SEND, getpid(), SIGUSR1);
        FAIL_IF(r != 0);
        FAIL_IF(sync_handled != before + 1);
        FAIL_IF(handler_problem != 0);
        FAIL_IF(memcmp(sync_in, sync_out, sizeof sync_in) != 0);
        /* MXCSR and the control word came back too. */
        uint8_t now[YMM_BYTES];
        uint32_t mxcsr;
        uint16_t fcw;
        ymm_snapshot(now, &mxcsr, &fcw);
        FAIL_IF(mxcsr != 0x1F80 || fcw != 0x37F);
    }
    FAIL_IF(signal_default(SIGUSR1) != 0);
    return 0;
}

/* The asynchronous case: signals from another thread land anywhere in a
 * long loop (by interrupt, not at a system call). */
static volatile int async_handled;
static volatile int async_stop;
static int64_t main_thread;

static void async_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig; (void)info; (void)context;
    async_handled++;
    ymm_scribble(0x3C);
}

static int sender(void *argument)
{
    int count = (int)(intptr_t)argument;
    for (int i = 0; i < count && !async_stop; i++) {
        signal_send_thread(main_thread, SIGUSR2);
        sleep_ms(2);
    }
    return 0;
}

int avx_async_signal_check(int signals)
{
    static uint8_t in[YMM_BYTES], out[YMM_BYTES];
    main_thread = thread_self();
    async_handled = 0;
    async_stop = 0;
    FAIL_IF(signal_handle(SIGUSR2, async_handler, 0) != 0);
    thread_t t;
    FAIL_IF(thread_create(&t, sender, (void *)(intptr_t)signals) != 0);
    uint64_t deadline = uptime_ms() + 60000;
    int round = 0, problem = 0;
    while (async_handled < signals && uptime_ms() < deadline) {
        ymm_pattern(in, 0xA51C, (uint32_t)round++);
        ymm_hold_spin(in, out, 300000);
        if (memcmp(in, out, sizeof in) != 0 && problem == 0) {
            printf("avxtest: a signal changed the interrupted code's registers (round %d)\n",
                   round);
            problem = __LINE__;
        }
    }
    async_stop = 1;
    int code;
    thread_join(t, &code);
    FAIL_IF(signal_default(SIGUSR2) != 0);
    FAIL_IF(async_handled < signals);
    fpu_defaults();
    return problem;
}

/* ------------------------------------------------------ clean starts -- */

static uint8_t thread_regs[YMM_BYTES];
static uint32_t thread_mxcsr;
static uint16_t thread_fcw;

static int clean_thread(void *argument)
{
    (void)argument;
    ymm_snapshot(thread_regs, &thread_mxcsr, &thread_fcw);
    return 0;
}

int avx_new_thread_is_clean(void)
{
    ymm_scribble(0x77);                 /* the creator's are anything but */
    thread_t t;
    int created = thread_create(&t, clean_thread, NULL);
    fpu_defaults();
    FAIL_IF(created != 0);
    int code = -1;
    FAIL_IF(thread_join(t, &code) != 0 || code != 0);
    FAIL_IF(!uppers_zero(thread_regs));
    FAIL_IF(thread_mxcsr != 0x1F80);
    FAIL_IF(thread_fcw != 0x37F);
    return 0;
}

int avx_spawn_is_clean(void)
{
    const char *argv[] = { "avxtest", "clean" };
    ymm_scribble(0x99);
    int64_t pid = spawn("avxtest", argv, 2);
    fpu_defaults();
    FAIL_IF(pid < 0);
    int code = -1;
    FAIL_IF(wait_child(pid, &code) < 0);
    FAIL_IF(code != 0);
    return 0;
}

int avx_started_clean(void)
{
    static uint8_t regs[YMM_BYTES];
    uint32_t mxcsr;
    uint16_t fcw;
    ymm_snapshot(regs, &mxcsr, &fcw);
    FAIL_IF(!uppers_zero(regs));
    FAIL_IF(mxcsr != 0x1F80);
    FAIL_IF(fcw != 0x37F);
    return 0;
}

int avx_execute_one(void)
{
    __asm__ volatile ("vpxor %%ymm1, %%ymm1, %%ymm1" : : : "xmm1");
    return 0;
}
