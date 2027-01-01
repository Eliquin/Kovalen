/*
 * signaltest - signals (SYS_SIGNAL, abi/signal.h; debt K3) the way a
 * program uses them.
 *
 *   - a handler runs, with the right signal_info
 *   - a signal arriving at any instruction leaves every register, the
 *     flags and the whole FPU/SSE state exactly as they were, even though
 *     the handler changed them all
 *   - a blocked signal stays pending until it is unblocked
 *   - SIGKILL can be neither caught nor blocked
 *   - a wait (sleep, futex, pipe read) ends with -EINTR, or goes on when
 *     the handler was installed with SIGNAL_RESTART
 *   - SIGCHLD with the child's pid and exit code; SIGNAL_SUSPEND
 *   - a signal without a handler ends the program (SIGCHLD: ignored)
 *   - faults (K95): a NULL read, a divide by zero, ud2 and int3 reach
 *     SIGSEGV/SIGFPE/SIGILL/SIGTRAP handlers, which move rip on; a fault
 *     with SIGSEGV ignored, or again inside its own handler, still crashes
 *   - queuing (K98): two SIGCHLDs with their own children, a thread's
 *     signal three times, a full queue merging; a restarted futex wait
 *     times out when the first call would have
 *   - the alternate stack (K96): refusals, handlers on it (nested ones
 *     further down), a stack overflow caught there
 *   - SYS_HANDLE_WAIT with signals (K239, K245): the mask set with the
 *     wait (a signal pending before it ends it), the old mask back, a
 *     watched blocked signal ending the wait without being taken
 *   - PROCESS_SPAWN_SIGNALS (K1242): the child's first mask and ignored
 *     signals as asked; older requests (56 bytes at a page's end, with an
 *     environment, SYS_SPAWN) still start a child blocking and ignoring
 *     nothing; SIGKILL ignored and an unused environment refused
 *
 * With no argument it runs all of these; exit code = failed checks. The
 * other modes are helpers for the tests above and for the kernel tests
 * (proc/signal_test.c) and termtest:
 *   sigstate0   exit 0 if nothing is blocked or ignored (K1242)
 *   sigstate1   exit 0 if only SIGUSR2 is blocked and only SIGUSR1 and
 *               SIGTERM are ignored (K1242)
 *   killme      catch and block SIGKILL (both refused), say "ready", wait
 *   selfusr1    send itself SIGUSR1 with no handler (ends the program)
 *   exit N      exit with code N at once
 *   termignore  handle SIGTERM by doing nothing; wait forever
 *   termclean   on SIGTERM, leave the main loop and exit with 42
 *   ctrlc       catch SIGINT twice, then exit 0 (termtest presses Ctrl+C)
 *   segvignored ignore SIGSEGV, then read address 0 (must still crash)
 *   segvtwice   a SIGSEGV handler that itself reads address 0 (crashes)
 *   stackoverflow  recurse forever; a SIGSEGV handler on the alternate
 *               stack sends the program on: exit 0
 *   stacknoalt  the same without an alternate stack (crashes)
 *   queueorder  SIGUSR1 blocked until a SIGUSR2; then exit with how many
 *               SIGUSR1s came (-1: not from senders 101, 102... in order)
 *   blockall    block every signal, handle SIGUSR2 (as "ready"), wait
 *   reaporder N N rounds of: SIGCHLD blocked, start a child, wait for it,
 *               unblock - its SIGCHLD must come right then (K280); exit
 *               code = the rounds where it did not
 *   fghand      run as the screen's foreground (SPAWN_FOREGROUND): a
 *               child of it may not hand the foreground on (only the
 *               holder does; audit 7, K964), the holder itself may, and
 *               takes it back; exit code = failed checks
 *   fgchild     fghand's child: try to hand the foreground to a child of
 *               its own; exit 0 if refused (-EPERM)
 *   suspendother PID  outside the foreground and not PID's ancestor:
 *               SCHED_SUSPEND of PID is refused as SIGNAL_SEND would be
 *               (audit 7, K970); exit 0 if so
 *   printrelease  a SIGUSR1 handler that prints, the signal arriving
 *               while printf gives the output lock back (stdio.c's test
 *               hook): must finish, exit 0 (audit 14, M3: it hung)
 */
#include "kovalen.h"

static int failures;

#define CHECK(cond, ...) do {                                           \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            printf("signaltest FAILED (line %d): ", __LINE__);          \
            printf(__VA_ARGS__);                                        \
            printf("\n");                                               \
        }                                                               \
    } while (0)

/* ---- a handler that counts --------------------------------------------- */

static volatile int handled[SIGNAL_MAX + 1];
static volatile int64_t last_sender;
static volatile int last_code;

static void counting_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)context;
    if (sig > 0 && sig <= SIGNAL_MAX)
        handled[sig]++;
    last_sender = info->sender_pid;
    last_code = info->code;
}

static void test_handler_runs(void)
{
    CHECK(signal_handle(SIGUSR1, counting_handler, 0) == 0, "signal_handle");
    handled[SIGUSR1] = 0;
    CHECK(signal_send(getpid(), SIGUSR1) == 0, "send to myself");
    /* Delivered as the sending call returned. */
    CHECK(handled[SIGUSR1] == 1, "the handler ran %d times", handled[SIGUSR1]);
    CHECK(last_sender == getpid(), "sender %ld", (long)last_sender);
    CHECK(last_code == SIGNAL_FROM_PROCESS, "code %d", last_code);
    /* Signal 0: only "may I", nothing is sent. */
    CHECK(signal_send(getpid(), 0) == 0, "signal 0");
    CHECK(handled[SIGUSR1] == 1, "signal 0 ran a handler");
    /* The old action comes back. */
    struct signal_action old;
    CHECK(signal_action(SIGUSR1, NULL, &old) == 0, "read the action");
    CHECK(old.handler == (uint64_t)(uintptr_t)counting_handler, "the old handler");
    CHECK(signal_default(SIGUSR1) == 0, "back to the default");
}

/* ---- every register survives ------------------------------------------- */

/* The values the loop puts in its registers, and what it finds there
 * after the handler. Not static: the assembly names them. */
uint64_t st_gpr_in[14] = {
    0x1111111111111111, 0x2222222222222222, 0x3333333333333333, 0x4444444444444444,
    0x5555555555555555, 0x6666666666666666, 0x7777777777777777, 0x8888888888888888,
    0x9999999999999999, 0xaaaaaaaaaaaaaaaa, 0xbbbbbbbbbbbbbbbb, 0xcccccccccccccccc,
    0xdddddddddddddddd, 0xeeeeeeeeeeeeeeee,
};
uint64_t st_gpr_out[14];
uint8_t st_xmm_in[16 * 16] __attribute__((aligned(16)));
uint8_t st_xmm_out[16 * 16] __attribute__((aligned(16)));
uint32_t st_mxcsr_in = 0x7f80;          /* round toward zero, all masked */
uint32_t st_mxcsr_out;
uint64_t st_flags_out;
volatile uint32_t st_arrived;           /* set by the handler (2: gave up) */
static volatile uint64_t st_seen_rax, st_seen_r15;
static volatile int64_t main_thread;

static void scribbling_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig; (void)info;
    st_seen_rax = context->rax;
    st_seen_r15 = context->r15;
    /* Change everything the program may not see changed. */
    uint32_t mxcsr = 0x1f80;
    __asm__ volatile (
        "pcmpeqd %%xmm0, %%xmm0\n pcmpeqd %%xmm1, %%xmm1\n pcmpeqd %%xmm2, %%xmm2\n"
        "pcmpeqd %%xmm3, %%xmm3\n pcmpeqd %%xmm4, %%xmm4\n pcmpeqd %%xmm5, %%xmm5\n"
        "pcmpeqd %%xmm6, %%xmm6\n pcmpeqd %%xmm7, %%xmm7\n pcmpeqd %%xmm8, %%xmm8\n"
        "pcmpeqd %%xmm9, %%xmm9\n pcmpeqd %%xmm10, %%xmm10\n pcmpeqd %%xmm11, %%xmm11\n"
        "pcmpeqd %%xmm12, %%xmm12\n pcmpeqd %%xmm13, %%xmm13\n pcmpeqd %%xmm14, %%xmm14\n"
        "pcmpeqd %%xmm15, %%xmm15\n"
        "ldmxcsr %0\n"
        "xor %%eax, %%eax\n xor %%ecx, %%ecx\n xor %%edx, %%edx\n xor %%esi, %%esi\n"
        "xor %%edi, %%edi\n xor %%r8d, %%r8d\n xor %%r9d, %%r9d\n xor %%r10d, %%r10d\n"
        "xor %%r11d, %%r11d\n"
        : : "m"(mxcsr)
        : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",
          "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "memory", "cc");
    st_arrived = 1;
}

static int sender_thread(void *argument)
{
    (void)argument;
    sleep_ms(50);
    signal_send_thread(main_thread, SIGUSR2);
    /* If it never arrives, let the loop end anyway. */
    for (int i = 0; i < 500 && st_arrived == 0; i++)
        sleep_ms(10);
    if (st_arrived == 0)
        st_arrived = 2;
    return 0;
}

static void test_registers_survive(void)
{
    for (int i = 0; i < 256; i++)
        st_xmm_in[i] = (uint8_t)(i * 7 + 3);
    st_arrived = 0;
    main_thread = thread_self();
    CHECK(signal_handle(SIGUSR2, scribbling_handler, 0) == 0, "signal_handle");
    thread_t sender;
    CHECK(thread_create(&sender, sender_thread, NULL) == 0, "thread_create");

    /* Fill every register, spin until the handler has run (it arrives
     * between two instructions of this loop: an interrupt on the way
     * back), then write them all out. rsp and rbp stay (the compiler's). */
    __asm__ volatile (
        "movdqa st_xmm_in+0(%%rip), %%xmm0\n   movdqa st_xmm_in+16(%%rip), %%xmm1\n"
        "movdqa st_xmm_in+32(%%rip), %%xmm2\n  movdqa st_xmm_in+48(%%rip), %%xmm3\n"
        "movdqa st_xmm_in+64(%%rip), %%xmm4\n  movdqa st_xmm_in+80(%%rip), %%xmm5\n"
        "movdqa st_xmm_in+96(%%rip), %%xmm6\n  movdqa st_xmm_in+112(%%rip), %%xmm7\n"
        "movdqa st_xmm_in+128(%%rip), %%xmm8\n movdqa st_xmm_in+144(%%rip), %%xmm9\n"
        "movdqa st_xmm_in+160(%%rip), %%xmm10\n movdqa st_xmm_in+176(%%rip), %%xmm11\n"
        "movdqa st_xmm_in+192(%%rip), %%xmm12\n movdqa st_xmm_in+208(%%rip), %%xmm13\n"
        "movdqa st_xmm_in+224(%%rip), %%xmm14\n movdqa st_xmm_in+240(%%rip), %%xmm15\n"
        "ldmxcsr st_mxcsr_in(%%rip)\n"
        "mov st_gpr_in+0(%%rip), %%rax\n   mov st_gpr_in+8(%%rip), %%rbx\n"
        "mov st_gpr_in+16(%%rip), %%rcx\n  mov st_gpr_in+24(%%rip), %%rdx\n"
        "mov st_gpr_in+32(%%rip), %%rsi\n  mov st_gpr_in+40(%%rip), %%rdi\n"
        "mov st_gpr_in+48(%%rip), %%r8\n   mov st_gpr_in+56(%%rip), %%r9\n"
        "mov st_gpr_in+64(%%rip), %%r10\n  mov st_gpr_in+72(%%rip), %%r11\n"
        "mov st_gpr_in+80(%%rip), %%r12\n  mov st_gpr_in+88(%%rip), %%r13\n"
        "mov st_gpr_in+96(%%rip), %%r14\n  mov st_gpr_in+104(%%rip), %%r15\n"
        "1: pause\n cmpl $0, st_arrived(%%rip)\n je 1b\n"
        "pushfq\n popq st_flags_out(%%rip)\n"
        "mov %%rax, st_gpr_out+0(%%rip)\n   mov %%rbx, st_gpr_out+8(%%rip)\n"
        "mov %%rcx, st_gpr_out+16(%%rip)\n  mov %%rdx, st_gpr_out+24(%%rip)\n"
        "mov %%rsi, st_gpr_out+32(%%rip)\n  mov %%rdi, st_gpr_out+40(%%rip)\n"
        "mov %%r8, st_gpr_out+48(%%rip)\n   mov %%r9, st_gpr_out+56(%%rip)\n"
        "mov %%r10, st_gpr_out+64(%%rip)\n  mov %%r11, st_gpr_out+72(%%rip)\n"
        "mov %%r12, st_gpr_out+80(%%rip)\n  mov %%r13, st_gpr_out+88(%%rip)\n"
        "mov %%r14, st_gpr_out+96(%%rip)\n  mov %%r15, st_gpr_out+104(%%rip)\n"
        "movdqa %%xmm0, st_xmm_out+0(%%rip)\n   movdqa %%xmm1, st_xmm_out+16(%%rip)\n"
        "movdqa %%xmm2, st_xmm_out+32(%%rip)\n  movdqa %%xmm3, st_xmm_out+48(%%rip)\n"
        "movdqa %%xmm4, st_xmm_out+64(%%rip)\n  movdqa %%xmm5, st_xmm_out+80(%%rip)\n"
        "movdqa %%xmm6, st_xmm_out+96(%%rip)\n  movdqa %%xmm7, st_xmm_out+112(%%rip)\n"
        "movdqa %%xmm8, st_xmm_out+128(%%rip)\n movdqa %%xmm9, st_xmm_out+144(%%rip)\n"
        "movdqa %%xmm10, st_xmm_out+160(%%rip)\n movdqa %%xmm11, st_xmm_out+176(%%rip)\n"
        "movdqa %%xmm12, st_xmm_out+192(%%rip)\n movdqa %%xmm13, st_xmm_out+208(%%rip)\n"
        "movdqa %%xmm14, st_xmm_out+224(%%rip)\n movdqa %%xmm15, st_xmm_out+240(%%rip)\n"
        "stmxcsr st_mxcsr_out(%%rip)\n"
        "ldmxcsr st_mxcsr_default(%%rip)\n"
        : : : "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11",
              "r12", "r13", "r14", "r15",
              "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",
              "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "memory", "cc");
    thread_join(sender, NULL);

    CHECK(st_arrived == 1, "the signal never arrived during the loop");
    if (st_arrived != 1)
        return;
    /* The handler saw the interrupted state... */
    CHECK(st_seen_rax == st_gpr_in[0], "context->rax %lx", (unsigned long)st_seen_rax);
    CHECK(st_seen_r15 == st_gpr_in[13], "context->r15 %lx", (unsigned long)st_seen_r15);
    /* ... and every bit of it came back. */
    for (int i = 0; i < 14; i++)
        CHECK(st_gpr_out[i] == st_gpr_in[i], "register %d: %lx", i,
              (unsigned long)st_gpr_out[i]);
    CHECK(memcmp(st_xmm_out, st_xmm_in, sizeof st_xmm_in) == 0, "the xmm registers changed");
    CHECK(st_mxcsr_out == st_mxcsr_in, "mxcsr %x", st_mxcsr_out);
    CHECK((st_flags_out & (1u << 10)) == 0, "the direction flag is set");
    CHECK(signal_default(SIGUSR2) == 0, "back to the default");
}
uint32_t st_mxcsr_default = 0x1f80;

/* ---- a forged FPU image ------------------------------------------------ */

/* The handler writes MXCSR reserved bits and an all-ones MXCSR_MASK into
 * the context: SIGNAL_RETURN must clear them with the processor's own
 * mask (audit 2: it used this one, and fxrstor faulted in the kernel). */
static void forging_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig; (void)info;
    uint32_t mxcsr = 0xFFFF1F80u, mask = 0xFFFFFFFFu;
    memcpy(context->fpu + 24, &mxcsr, 4);
    memcpy(context->fpu + 28, &mask, 4);
}

static void test_forged_fpu_image(void)
{
    CHECK(signal_handle(SIGUSR1, forging_handler, 0) == 0, "signal_handle");
    CHECK(signal_send(getpid(), SIGUSR1) == 0, "send to myself");
    uint32_t now = 0;
    __asm__ volatile ("stmxcsr %0" : "=m"(now));
    CHECK(now == 0x1F80u, "mxcsr after the forged return: %x", now);
    uint32_t standard = 0x1F80u;
    __asm__ volatile ("ldmxcsr %0" : : "m"(standard));
    CHECK(signal_default(SIGUSR1) == 0, "back to the default");
}

/* ---- the mask ---------------------------------------------------------- */

static void test_mask(void)
{
    CHECK(signal_handle(SIGUSR1, counting_handler, 0) == 0, "signal_handle");
    handled[SIGUSR1] = 0;
    uint64_t old = 0;
    CHECK(signal_mask(SIGNAL_BLOCK, SIGNAL_BIT(SIGUSR1), &old) == 0, "block");
    CHECK((old & SIGNAL_BIT(SIGUSR1)) == 0, "it was blocked before");
    CHECK(signal_send(getpid(), SIGUSR1) == 0, "send");
    CHECK(signal_send(getpid(), SIGUSR1) == 0, "send again");
    sleep_ms(20);
    CHECK(handled[SIGUSR1] == 0, "a blocked signal's handler ran");
    uint64_t pending = 0;
    CHECK(signal_pending(&pending) == 0, "pending");
    CHECK(pending & SIGNAL_BIT(SIGUSR1), "not pending: %lx", (unsigned long)pending);
    /* Unblocking delivers both as the call returns (queued, K98). */
    CHECK(signal_mask(SIGNAL_UNBLOCK, SIGNAL_BIT(SIGUSR1), NULL) == 0, "unblock");
    CHECK(handled[SIGUSR1] == 2, "after unblocking it ran %d times", handled[SIGUSR1]);
    CHECK(signal_pending(&pending) == 0 && !(pending & SIGNAL_BIT(SIGUSR1)), "still pending");

    /* SIGKILL can't be blocked: the mask just doesn't take it. */
    CHECK(signal_mask(SIGNAL_BLOCK, SIGNAL_BIT(SIGKILL), NULL) == 0, "block SIGKILL");
    uint64_t now = 0;
    CHECK(signal_mask(SIGNAL_BLOCK, 0, &now) == 0, "read the mask");
    CHECK((now & SIGNAL_BIT(SIGKILL)) == 0, "SIGKILL in the mask");
    CHECK(signal_mask(SIGNAL_SETMASK, 0, NULL) == 0, "clear the mask");
    CHECK(signal_default(SIGUSR1) == 0, "back to the default");
}

/* ---- the wait helpers: a thread that signals the main thread ---------- */

struct poke {
    int     delay_ms;
    int     sig;
    /* After signalling: wake the futex, or write to the pipe. */
    volatile uint32_t *futex;
    int     pipe_write;
};

static int poker(void *argument)
{
    struct poke *poke = argument;
    sleep_ms((uint64_t)poke->delay_ms);
    signal_send_thread(main_thread, poke->sig);
    sleep_ms(100);
    if (poke->futex != NULL) {
        *poke->futex = 1;
        futex_wake(poke->futex, 1);
    }
    if (poke->pipe_write >= 0)
        file_write(poke->pipe_write, "x", 1);
    return 0;
}

static thread_t poke_main(struct poke *poke)
{
    thread_t t = -1;
    if (thread_create(&t, poker, poke) != 0)
        CHECK(false, "thread_create");
    return t;
}

/* K857: a handler that turns the restarted call into another one. The
 * kernel kept the first call's deadline and handed it to whatever call
 * came back from that place: a futex wait forever's "no deadline" given
 * to SYS_SLEEP stopped the kernel (an assertion). Now the deadline goes
 * only to the same call: the sleep takes its own 50 ms. */
static void sleep_instead_handler(int sig, struct signal_info *info,
                                  struct signal_context *context)
{
    (void)info;
    handled[sig]++;
    context->rax = SYS_SLEEP;
    context->rdi = 50;
}

/* The outside review of src/sync: a futex sleeper moved by FUTEX_REQUEUE
 * and then interrupted by a signal leaves from the futex it was moved to
 * (its bucket changed under it): -EINTR, the handler ran, and nobody is
 * left on either word. */
static volatile uint32_t rq_a, rq_b;
static volatile long rq_moved;

static int requeue_then_signal(void *argument)
{
    (void)argument;
    sleep_ms(50);
    rq_moved = syscall5(SYS_FUTEX, FUTEX_REQUEUE, (uint64_t)&rq_a, 0 | (1ull << 32),
                        (uint64_t)&rq_b, 0);
    sleep_ms(20);
    signal_send_thread(main_thread, SIGUSR1);
    return 0;
}

static void test_requeued_wait_interrupted(void)
{
    main_thread = thread_self();
    CHECK(signal_handle(SIGUSR1, counting_handler, 0) == 0, "signal_handle");
    for (int round = 0; round < 3; round++) {
        rq_a = 0;
        rq_b = 0;
        rq_moved = -1;
        handled[SIGUSR1] = 0;
        thread_t t = -1;
        CHECK(thread_create(&t, requeue_then_signal, NULL) == 0, "thread_create");
        int r = futex_wait(&rq_a, 0, 5000);
        thread_join(t, NULL);
        CHECK(rq_moved == 1, "the requeue moved %ld", rq_moved);
        CHECK(r == -EINTR, "the requeued futex_wait gave %d", r);
        CHECK(handled[SIGUSR1] == 1, "the handler ran %d times", handled[SIGUSR1]);
        CHECK(futex_wake(&rq_b, 10) == 0, "a waiter was left on the target");
        CHECK(futex_wake(&rq_a, 10) == 0, "a waiter was left on the source");
    }
    CHECK(signal_default(SIGUSR1) == 0, "back to the default");
}

static void test_restart_as_another_call(void)
{
    static volatile uint32_t word;
    word = 0;
    handled[SIGUSR1] = 0;
    CHECK(signal_handle(SIGUSR1, sleep_instead_handler, SIGNAL_RESTART) == 0, "signal_handle");
    struct poke poke = { .delay_ms = 50, .sig = SIGUSR1, .futex = NULL, .pipe_write = -1 };
    thread_t t = poke_main(&poke);
    uint64_t start = uptime_ms();
    int r = futex_wait(&word, 0, TIMEOUT_FOREVER);
    uint64_t took = uptime_ms() - start;
    thread_join(t, NULL);
    CHECK(r == 0, "the futex wait made again as a sleep gave %d", r);
    CHECK(took >= 90 && took < 3000, "it took %lu ms (50 ms, then the 50 ms sleep)",
          (unsigned long)took);
    CHECK(handled[SIGUSR1] == 1, "the handler ran %d times", handled[SIGUSR1]);
    CHECK(signal_default(SIGUSR1) == 0, "signal_default");
}

static void test_eintr_and_restart(void)
{
    main_thread = thread_self();

    /* sleep: -EINTR at once... */
    CHECK(signal_handle(SIGUSR1, counting_handler, 0) == 0, "signal_handle");
    handled[SIGUSR1] = 0;
    struct poke poke = { .delay_ms = 50, .sig = SIGUSR1, .futex = NULL, .pipe_write = -1 };
    thread_t t = poke_main(&poke);
    uint64_t start = uptime_ms();
    int r = sleep_ms(5000);
    uint64_t took = uptime_ms() - start;
    thread_join(t, NULL);
    CHECK(r == -EINTR, "sleep gave %d", r);
    CHECK(took < 3000, "sleep was not cut short (%lu ms)", (unsigned long)took);
    CHECK(handled[SIGUSR1] == 1, "the handler ran %d times", handled[SIGUSR1]);

    /* ... or, with SIGNAL_RESTART, the rest of the sleep. */
    CHECK(signal_handle(SIGUSR1, counting_handler, SIGNAL_RESTART) == 0, "signal_handle");
    handled[SIGUSR1] = 0;
    t = poke_main(&poke);
    start = uptime_ms();
    r = sleep_ms(600);
    took = uptime_ms() - start;
    thread_join(t, NULL);
    CHECK(r == 0, "restarted sleep gave %d", r);
    CHECK(took >= 590 && took < 2500, "restarted sleep took %lu ms", (unsigned long)took);
    CHECK(handled[SIGUSR1] == 1, "the handler ran %d times", handled[SIGUSR1]);

    /* futex: -EINTR... */
    static volatile uint32_t word;
    CHECK(signal_handle(SIGUSR1, counting_handler, 0) == 0, "signal_handle");
    word = 0;
    handled[SIGUSR1] = 0;
    poke.futex = NULL;
    t = poke_main(&poke);
    r = futex_wait(&word, 0, 5000);
    thread_join(t, NULL);
    CHECK(r == -EINTR, "futex_wait gave %d", r);
    CHECK(handled[SIGUSR1] == 1, "the handler ran %d times", handled[SIGUSR1]);

    /* ... or restarted: it ends when woken, after the handler. */
    CHECK(signal_handle(SIGUSR1, counting_handler, SIGNAL_RESTART) == 0, "signal_handle");
    word = 0;
    handled[SIGUSR1] = 0;
    poke.futex = &word;
    t = poke_main(&poke);
    r = futex_wait(&word, 0, 5000);
    thread_join(t, NULL);
    CHECK(r == 0 || r == -EAGAIN, "restarted futex_wait gave %d", r);
    CHECK(word == 1, "the futex returned before it was woken");
    CHECK(handled[SIGUSR1] == 1, "the handler ran %d times", handled[SIGUSR1]);
    poke.futex = NULL;

    /* ... and a restarted futex wait times out when the FIRST call would
     * have (K98): 300 ms in, a handler; 600 ms after the start, -ETIMEDOUT
     * - not 600 ms after the restart (900). */
    word = 0;
    handled[SIGUSR1] = 0;
    poke.delay_ms = 300;
    t = poke_main(&poke);
    start = uptime_ms();
    r = futex_wait(&word, 0, 600);
    took = uptime_ms() - start;
    thread_join(t, NULL);
    poke.delay_ms = 50;
    CHECK(r == -ETIMEDOUT, "restarted futex_wait with a timeout gave %d", r);
    CHECK(took >= 590 && took < 850, "restarted futex_wait took %lu ms (the remaining time: "
          "about 600)", (unsigned long)took);
    CHECK(handled[SIGUSR1] == 1, "the handler ran %d times", handled[SIGUSR1]);

    /* pipe read: -EINTR... */
    int ends[2];
    CHECK(pipe_create(ends, 0) == 0, "pipe_create");
    CHECK(signal_handle(SIGUSR1, counting_handler, 0) == 0, "signal_handle");
    handled[SIGUSR1] = 0;
    t = poke_main(&poke);
    char c = 0;
    long n = file_read(ends[0], &c, 1);
    thread_join(t, NULL);
    CHECK(n == -EINTR, "pipe read gave %ld", n);
    CHECK(handled[SIGUSR1] == 1, "the handler ran %d times", handled[SIGUSR1]);

    /* ... or restarted: it returns the byte written after the signal. */
    CHECK(signal_handle(SIGUSR1, counting_handler, SIGNAL_RESTART) == 0, "signal_handle");
    handled[SIGUSR1] = 0;
    poke.pipe_write = ends[1];
    t = poke_main(&poke);
    n = file_read(ends[0], &c, 1);
    thread_join(t, NULL);
    CHECK(n == 1 && c == 'x', "restarted pipe read gave %ld '%c'", n, c);
    CHECK(handled[SIGUSR1] == 1, "the handler ran %d times", handled[SIGUSR1]);
    handle_close(ends[0]);
    handle_close(ends[1]);

    /* An ignored signal never interrupts anything. */
    CHECK(signal_ignore(SIGUSR1) == 0, "signal_ignore");
    poke.pipe_write = -1;
    t = poke_main(&poke);
    start = uptime_ms();
    r = sleep_ms(300);
    took = uptime_ms() - start;
    thread_join(t, NULL);
    CHECK(r == 0 && took >= 290, "an ignored signal cut a sleep: %d after %lu ms", r,
          (unsigned long)took);
    CHECK(signal_default(SIGUSR1) == 0, "back to the default");
}

/* ---- children: SIGKILL, defaults, SIGCHLD ------------------------------ */

static volatile int64_t child_pid_seen;
static volatile int child_status_seen;

static void child_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)context;
    handled[sig]++;
    child_pid_seen = info->child_pid;
    child_status_seen = info->status;
}

static int run_child(const char *mode, const char *argument)
{
    const char *argv[] = { "signaltest", mode, argument };
    int64_t pid = spawn("signaltest", argv, argument != NULL ? 3 : 2);
    if (pid < 0)
        return -99999;
    int code = -99998;
    wait_child(pid, &code);
    return code;
}

static void test_children(void)
{
    /* A signal with no handler ends the program. */
    CHECK(run_child("selfusr1", NULL) == EXIT_SIGNALED(SIGUSR1),
          "selfusr1 ended with %d", run_child("selfusr1", NULL));

    /* SIGKILL ends it even though it tried to catch and block it. */
    int ends[2];
    CHECK(pipe_create(ends, 0) == 0, "pipe_create");
    const char *argv[] = { "signaltest", "killme" };
    int64_t pid = spawn_with("signaltest", argv, 2, PIPE_SPAWN_INHERIT, ends[1],
                             PIPE_SPAWN_INHERIT);
    CHECK(pid > 0, "spawn_with: %ld", (long)pid);
    handle_close(ends[1]);
    if (pid > 0) {
        char said[16] = { 0 };
        long n = file_read(ends[0], said, sizeof said - 1);
        CHECK(n > 0 && strstr(said, "ready") != NULL, "killme said %ld '%s'", n, said);
        CHECK(signal_send(pid, SIGKILL) == 0, "send SIGKILL");
        int code = 0;
        wait_child(pid, &code);
        CHECK(code == EXIT_KILLED, "killme ended with %d", code);
    }
    handle_close(ends[0]);

    /* SIGCHLD: told who ended and how; SIGNAL_SUSPEND waits for it. */
    CHECK(signal_handle(SIGCHLD, child_handler, 0) == 0, "signal_handle");
    handled[SIGCHLD] = 0;
    uint64_t old;
    CHECK(signal_mask(SIGNAL_BLOCK, SIGNAL_BIT(SIGCHLD), &old) == 0, "block");
    const char *exit7[] = { "signaltest", "exit", "7" };
    pid = spawn("signaltest", exit7, 3);
    CHECK(pid > 0, "spawn");
    int r = signal_suspend(old & ~SIGNAL_BIT(SIGCHLD));
    CHECK(r == -EINTR, "signal_suspend gave %d", r);
    CHECK(handled[SIGCHLD] == 1, "SIGCHLD ran %d times", handled[SIGCHLD]);
    CHECK(child_pid_seen == pid, "child pid %ld, not %ld", (long)child_pid_seen, (long)pid);
    CHECK(child_status_seen == 7, "child status %d", child_status_seen);
    /* The mask is the one from before the suspend again. */
    uint64_t now = 0;
    signal_mask(SIGNAL_BLOCK, 0, &now);
    CHECK(now & SIGNAL_BIT(SIGCHLD), "suspend did not put the mask back");
    int code = 0;
    wait_child(pid, &code);
    CHECK(code == 7, "exit 7 gave %d", code);
    signal_mask(SIGNAL_SETMASK, old, NULL);
    CHECK(signal_default(SIGCHLD) == 0, "back to the default");
}

/* ---- bad requests ------------------------------------------------------ */

static void test_refusals(void)
{
    struct signal_action a = {
        .handler = (uint64_t)(uintptr_t)counting_handler,
        .restorer = (uint64_t)(uintptr_t)signal_restorer,
    };
    CHECK(signal_action(SIGKILL, &a, NULL) == -EINVAL, "a SIGKILL handler was taken");
    CHECK(signal_action(0, &a, NULL) == -EINVAL, "signal 0");
    CHECK(signal_action(SIGNAL_MAX + 1, &a, NULL) == -EINVAL, "signal 65");
    CHECK(signal_send(getpid(), SIGNAL_MAX + 1) == -EINVAL, "send 65");
    CHECK(signal_send(999999, SIGUSR1) == -ESRCH, "send to nobody");
    /* SIGNAL_RETURN outside a handler: there is no frame. */
    CHECK(syscall2(SYS_SIGNAL, SIGNAL_RETURN, 0) == -EINVAL, "a stray SIGNAL_RETURN");
}

/* ---- queued signals (K98) ---------------------------------------------- */

#define SEEN_MAX 8
static volatile int seen_count;
static volatile int64_t seen_pid[SEEN_MAX];
static volatile int seen_status[SEEN_MAX], seen_code[SEEN_MAX];

static void recording_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)context;
    handled[sig]++;
    int i = seen_count;
    if (i < SEEN_MAX) {
        seen_pid[i] = sig == SIGCHLD ? info->child_pid : info->sender_pid;
        seen_status[i] = info->status;
        seen_code[i] = info->code;
        seen_count = i + 1;
    }
}

static void test_queue(void)
{
    /* Two children end while SIGCHLD is blocked: two deliveries, each
     * with its own child's pid and exit code. */
    CHECK(signal_handle(SIGCHLD, recording_handler, 0) == 0, "signal_handle");
    handled[SIGCHLD] = 0;
    seen_count = 0;
    uint64_t old;
    CHECK(signal_mask(SIGNAL_BLOCK, SIGNAL_BIT(SIGCHLD), &old) == 0, "block");
    const char *exit3[] = { "signaltest", "exit", "3" };
    const char *exit5[] = { "signaltest", "exit", "5" };
    int64_t a = spawn("signaltest", exit3, 3), b = spawn("signaltest", exit5, 3);
    CHECK(a > 0 && b > 0, "spawn: %ld %ld", (long)a, (long)b);
    int code = 0;
    wait_child(a, &code);
    wait_child(b, &code);
    CHECK(handled[SIGCHLD] == 0, "a blocked SIGCHLD ran");
    CHECK(signal_mask(SIGNAL_SETMASK, old, NULL) == 0, "unblock");
    CHECK(handled[SIGCHLD] == 2, "SIGCHLD ran %d times, not 2", handled[SIGCHLD]);
    if (seen_count == 2) {
        int a_first = seen_pid[0] == a;
        CHECK(seen_pid[a_first ? 0 : 1] == a && seen_pid[a_first ? 1 : 0] == b,
              "children %ld %ld, not %ld %ld", (long)seen_pid[0], (long)seen_pid[1],
              (long)a, (long)b);
        CHECK(seen_status[a_first ? 0 : 1] == 3 && seen_status[a_first ? 1 : 0] == 5,
              "statuses %d %d", seen_status[0], seen_status[1]);
    }
    CHECK(signal_default(SIGCHLD) == 0, "back to the default");

    /* Sent to one thread three times: three deliveries. */
    CHECK(signal_handle(SIGUSR2, recording_handler, 0) == 0, "signal_handle");
    handled[SIGUSR2] = 0;
    seen_count = 0;
    CHECK(signal_mask(SIGNAL_BLOCK, SIGNAL_BIT(SIGUSR2), NULL) == 0, "block");
    for (int i = 0; i < 3; i++)
        CHECK(signal_send_thread(thread_self(), SIGUSR2) == 0, "send_thread");
    CHECK(signal_mask(SIGNAL_UNBLOCK, SIGNAL_BIT(SIGUSR2), NULL) == 0, "unblock");
    CHECK(handled[SIGUSR2] == 3, "SIGUSR2 to the thread ran %d times", handled[SIGUSR2]);
    CHECK(seen_count == 3 && seen_code[2] == SIGNAL_FROM_THREAD, "code %d", seen_code[2]);
    CHECK(signal_default(SIGUSR2) == 0, "back to the default");

    /* The queue is full after SIGNAL_QUEUE_PROCESS: what comes after merges
     * with the pending one - still delivered, but not again. */
    CHECK(signal_handle(SIGUSR1, counting_handler, 0) == 0, "signal_handle");
    handled[SIGUSR1] = 0;
    CHECK(signal_mask(SIGNAL_BLOCK, SIGNAL_BIT(SIGUSR1), NULL) == 0, "block");
    for (int i = 0; i < 1 + SIGNAL_QUEUE_PROCESS + 10; i++)
        CHECK(signal_send(getpid(), SIGUSR1) == 0, "send %d", i);
    CHECK(signal_mask(SIGNAL_UNBLOCK, SIGNAL_BIT(SIGUSR1), NULL) == 0, "unblock");
    CHECK(handled[SIGUSR1] == 1 + SIGNAL_QUEUE_PROCESS, "a full queue: ran %d times, not %d",
          handled[SIGUSR1], 1 + SIGNAL_QUEUE_PROCESS);
    uint64_t pending = 0;
    CHECK(signal_pending(&pending) == 0 && !(pending & SIGNAL_BIT(SIGUSR1)), "still pending");
    /* It queues again once there is room. */
    handled[SIGUSR1] = 0;
    CHECK(signal_mask(SIGNAL_BLOCK, SIGNAL_BIT(SIGUSR1), NULL) == 0, "block");
    signal_send(getpid(), SIGUSR1);
    signal_send(getpid(), SIGUSR1);
    CHECK(signal_mask(SIGNAL_UNBLOCK, SIGNAL_BIT(SIGUSR1), NULL) == 0, "unblock");
    CHECK(handled[SIGUSR1] == 2, "after the full queue: ran %d times", handled[SIGUSR1]);

    /* Ignoring a signal throws away what is queued of it. */
    handled[SIGUSR1] = 0;
    CHECK(signal_mask(SIGNAL_BLOCK, SIGNAL_BIT(SIGUSR1), NULL) == 0, "block");
    for (int i = 0; i < 4; i++)
        signal_send(getpid(), SIGUSR1);
    CHECK(signal_ignore(SIGUSR1) == 0, "signal_ignore");
    CHECK(signal_handle(SIGUSR1, counting_handler, 0) == 0, "signal_handle");
    CHECK(signal_mask(SIGNAL_UNBLOCK, SIGNAL_BIT(SIGUSR1), NULL) == 0, "unblock");
    CHECK(handled[SIGUSR1] == 0, "an ignored queue still ran %d times", handled[SIGUSR1]);
    CHECK(signal_default(SIGUSR1) == 0, "back to the default");
}

/* ---- the alternate stack (K96) ----------------------------------------- */

static uint8_t alt_stack[SIGNAL_STACK_SIZE] __attribute__((aligned(16)));
static volatile uint64_t alt_outer_local, alt_inner_local;
static volatile int alt_flags_inside, alt_change_inside, alt_canary_ok;

static bool in_alt_stack(uint64_t address)
{
    return address >= (uint64_t)(uintptr_t)alt_stack &&
           address < (uint64_t)(uintptr_t)alt_stack + sizeof alt_stack;
}

static void inner_alt_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)info; (void)context;
    volatile int local = sig;
    alt_inner_local = (uint64_t)(uintptr_t)&local;
}

static void outer_alt_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig; (void)info; (void)context;
    volatile uint8_t canary[64];
    for (int i = 0; i < 64; i++)
        canary[i] = (uint8_t)(i ^ 0x5a);
    alt_outer_local = (uint64_t)(uintptr_t)canary;
    struct signal_stack now;
    alt_flags_inside = signal_altstack(NULL, &now) == 0 ? (int)now.flags : -1;
    /* Not while running on it. */
    struct signal_stack off = { .flags = SIGNAL_STACK_DISABLE };
    alt_change_inside = signal_altstack(&off, NULL);
    /* A second signal, also SIGNAL_ONSTACK, arrives as this call returns:
     * its frame must go below this one, not at the top over it. */
    signal_send(getpid(), SIGUSR2);
    int ok = 1;
    for (int i = 0; i < 64; i++)
        if (canary[i] != (uint8_t)(i ^ 0x5a))
            ok = 0;
    alt_canary_ok = ok;
}

static void plain_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig; (void)info; (void)context;
    volatile int local = 0;
    alt_outer_local = (uint64_t)(uintptr_t)&local;
}

static void test_alt_stack(void)
{
    struct signal_stack s;
    CHECK(signal_altstack(NULL, &s) == 0 && s.flags == SIGNAL_STACK_DISABLE,
          "a new thread has an alternate stack: flags %u", s.flags);

    /* Refusals. */
    struct signal_stack bad = { .base = (uint64_t)(uintptr_t)alt_stack,
                                .size = sizeof alt_stack, .flags = 4 };
    CHECK(signal_altstack(&bad, NULL) == -EINVAL, "unknown flags");
    bad.flags = 0;
    bad.size = SIGNAL_STACK_MIN - 1;
    CHECK(signal_altstack(&bad, NULL) == -ENOMEM, "too small");
    bad.size = sizeof alt_stack;
    bad.base = 0;
    CHECK(signal_altstack(&bad, NULL) == -EINVAL, "base 0");
    bad.base = 0x00007ffffffff000ull;
    bad.size = 1ull << 20;
    CHECK(signal_altstack(&bad, NULL) == -EINVAL, "past the end of user space");
    bad.base = 0xffff800000000000ull;
    bad.size = sizeof alt_stack;
    CHECK(signal_altstack(&bad, NULL) == -EINVAL, "a kernel address");
    CHECK(syscall3(SYS_SIGNAL, SIGNAL_ALTSTACK, 8, 0) == -EFAULT, "an unreadable new");
    CHECK(syscall3(SYS_SIGNAL, SIGNAL_ALTSTACK, 0, 8) == -EFAULT, "an unwritable old");
    CHECK(signal_altstack(NULL, &s) == 0 && s.flags == SIGNAL_STACK_DISABLE,
          "a refused request changed it");

    /* Set and read back. */
    struct signal_stack good = { .base = (uint64_t)(uintptr_t)alt_stack,
                                 .size = sizeof alt_stack, .flags = 0 };
    CHECK(signal_altstack(&good, &s) == 0, "set the alternate stack");
    CHECK(s.flags == SIGNAL_STACK_DISABLE, "old flags %u", s.flags);
    CHECK(signal_altstack(NULL, &s) == 0 && s.flags == 0 && s.base == good.base &&
          s.size == good.size, "read back: %u %lx %lu", s.flags, (unsigned long)s.base,
          (unsigned long)s.size);

    /* A SIGNAL_ONSTACK handler runs on it, says so, can't change it, and a
     * nested one goes further down. */
    CHECK(signal_handle(SIGUSR1, outer_alt_handler, SIGNAL_ONSTACK) == 0, "signal_handle");
    CHECK(signal_handle(SIGUSR2, inner_alt_handler, SIGNAL_ONSTACK) == 0, "signal_handle");
    alt_outer_local = alt_inner_local = 0;
    alt_canary_ok = 0;
    CHECK(signal_send(getpid(), SIGUSR1) == 0, "send");
    CHECK(in_alt_stack(alt_outer_local), "the handler ran at %lx",
          (unsigned long)alt_outer_local);
    CHECK(in_alt_stack(alt_inner_local) && alt_inner_local < alt_outer_local,
          "the nested handler ran at %lx (outer %lx)", (unsigned long)alt_inner_local,
          (unsigned long)alt_outer_local);
    CHECK(alt_canary_ok, "the nested handler overwrote the running one");
    CHECK(alt_flags_inside == (int)SIGNAL_STACK_ONSTACK, "flags inside %d", alt_flags_inside);
    CHECK(alt_change_inside == -EPERM, "changed it while on it: %d", alt_change_inside);
    CHECK(signal_altstack(NULL, &s) == 0 && s.flags == 0, "still on it after: %u", s.flags);

    /* A handler without SIGNAL_ONSTACK stays on the thread's stack. */
    CHECK(signal_handle(SIGUSR1, plain_handler, 0) == 0, "signal_handle");
    alt_outer_local = 0;
    CHECK(signal_send(getpid(), SIGUSR1) == 0, "send");
    CHECK(alt_outer_local != 0 && !in_alt_stack(alt_outer_local),
          "a plain handler ran at %lx", (unsigned long)alt_outer_local);

    /* Disabled: SIGNAL_ONSTACK handlers use the thread's stack again. */
    struct signal_stack off = { .flags = SIGNAL_STACK_DISABLE };
    CHECK(signal_altstack(&off, NULL) == 0, "disable");
    CHECK(signal_altstack(NULL, &s) == 0 && s.flags == SIGNAL_STACK_DISABLE, "disabled: %u",
          s.flags);
    CHECK(signal_handle(SIGUSR2, inner_alt_handler, SIGNAL_ONSTACK) == 0, "signal_handle");
    alt_inner_local = 0;
    CHECK(signal_send(getpid(), SIGUSR2) == 0, "send");
    CHECK(alt_inner_local != 0 && !in_alt_stack(alt_inner_local),
          "a disabled stack was used: %lx", (unsigned long)alt_inner_local);
    signal_default(SIGUSR1);
    signal_default(SIGUSR2);

    /* Running out of stack: caught on the alternate stack, and the program
     * goes on (exit 0); without one, the crash as before. */
    int code = run_child("stackoverflow", NULL);
    CHECK(code == 0, "stackoverflow ended with %d", code);
    code = run_child("stacknoalt", NULL);
    CHECK(code == EXIT_CRASHED(14), "stacknoalt ended with %d", code);
}

/* The stack overflow helpers (modes stackoverflow, stacknoalt). */
static volatile bool keep_recursing = true;
static volatile uint64_t overflow_resume_sp;
static volatile int overflow_on_alt, overflow_code, overflow_vector;

static int recurse(int depth)
{
    volatile char pad[256];
    pad[0] = (char)depth;
    if (!keep_recursing)
        return 0;
    return recurse(depth + 1) + pad[0];
}

/* Where the SIGSEGV handler sends the program: the main stack again, well
 * above what the recursion used up. */
static __attribute__((noreturn, used)) void overflow_recovered(void)
{
    printf("signaltest: stack overflow caught (on the alternate stack: %d)\n", overflow_on_alt);
    exit(overflow_on_alt && overflow_code == SIGNAL_FROM_FAULT && overflow_vector == 14 ? 0 : 1);
}

static void overflow_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig;
    volatile int local = 0;
    overflow_on_alt = in_alt_stack((uint64_t)(uintptr_t)&local);
    overflow_code = info->code;
    overflow_vector = info->status;
    /* Like longjmp: go on in overflow_recovered, on the old stack, as if
     * it had been called there (rsp + 8 16-byte aligned). */
    context->rip = (uint64_t)(uintptr_t)overflow_recovered;
    context->rsp = overflow_resume_sp;
}

static int stack_overflow(bool with_alt)
{
    uint64_t sp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(sp));
    overflow_resume_sp = ((sp - 4096) & ~15ull) - 8;
    if (with_alt) {
        struct signal_stack s = { .base = (uint64_t)(uintptr_t)alt_stack,
                                  .size = sizeof alt_stack, .flags = 0 };
        if (signal_altstack(&s, NULL) != 0)
            return 2;
    }
    signal_handle(SIGSEGV, overflow_handler, SIGNAL_ONSTACK);
    return recurse(0);
}

/* ---- helper modes ------------------------------------------------------ */

/* queueorder: SIGUSR1 blocked until SIGUSR2 comes, then the SIGUSR1s the
 * kernel test sent must arrive in order, senders 101, 102, ... */
static volatile int usr2_seen;

static void usr2_flag_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig; (void)info; (void)context;
    usr2_seen = 1;
}

static volatile int term_seen;

static void term_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig; (void)info; (void)context;
    term_seen++;
}

/* Address 8, through a variable the compiler can't see through. */
static volatile int *volatile bad_pointer = (volatile int *)(uintptr_t)8;

static void nested_fault_handler(int sig, struct signal_info *info,
                                 struct signal_context *context)
{
    (void)sig; (void)info; (void)context;
    *bad_pointer = 1;                   /* SIGSEGV is blocked here: a crash */
}

/* reaporder (K280): once a wait for a child has returned, that child's
 * SIGCHLD has been sent, so a program that waits for every child it
 * starts never gets one of them late, in some later step. Each round
 * blocks SIGCHLD, starts a child, waits for it and unblocks: exactly one
 * SIGCHLD must be delivered as the unblock returns. */
static int reap_order(const char *rounds_text)
{
    int64_t rounds = 0;
    parse_int(rounds_text, &rounds);
    signal_handle(SIGCHLD, counting_handler, 0);
    const char *exit0[] = { "signaltest", "exit", "0" };
    int wrong = 0;
    for (int64_t i = 0; i < rounds; i++) {
        handled[SIGCHLD] = 0;
        signal_mask(SIGNAL_BLOCK, SIGNAL_BIT(SIGCHLD), NULL);
        int64_t pid = spawn("signaltest", exit0, 3);
        if (pid < 0) {
            printf("signaltest reaporder: spawn gave %ld\n", (long)pid);
            return 1000;
        }
        int code = -1;
        wait_child(pid, &code);
        signal_mask(SIGNAL_UNBLOCK, SIGNAL_BIT(SIGCHLD), NULL);
        int seen = handled[SIGCHLD];
        if (seen != 1) {
            wrong++;
            printf("signaltest reaporder: round %ld: SIGCHLD ran %d times as it was "
                   "unblocked, not 1\n", (long)i, seen);
            sleep_ms(20);               /* a late one lands before the next round */
        }
    }
    signal_default(SIGCHLD);
    return wrong;
}

/* printrelease: stdio.c calls this while it gives the output lock back. */
extern void (*stdio_release_hook_for_tests)(void);
static volatile int print_handler_ran;

static void print_handler(int signal, struct signal_info *info, struct signal_context *context)
{
    (void)signal; (void)info; (void)context;
    printf("signaltest printrelease: the handler prints\n");
    print_handler_ran++;
}

static void send_while_releasing(void)
{
    stdio_release_hook_for_tests = NULL;            /* once */
    signal_send(getpid(), SIGUSR1);                 /* delivered on return */
}

static int print_at_release(void)
{
    if (signal_handle(SIGUSR1, print_handler, 0) < 0)
        return 2;
    stdio_release_hook_for_tests = send_while_releasing;
    printf("signaltest printrelease: the main code prints\n");
    printf("signaltest printrelease: %s\n", print_handler_ran == 1 ? "passed" : "FAILED");
    return print_handler_ran == 1 ? 0 : 1;
}

/* ---- PROCESS_SPAWN_SIGNALS (K1242) ------------------------------------- */

/* "sigstate0": nothing blocked, nothing ignored (an older request, which
 * knows nothing of the new flag). "sigstate1": SIGUSR2 blocked only, and
 * SIGUSR1 and SIGTERM ignored only. Exit 0 when it holds. */
static int sigstate_main(int which)
{
    uint64_t want_blocked = which == 1 ? SIGNAL_BIT(SIGUSR2) : 0;
    uint64_t want_ignored = which == 1 ? SIGNAL_BIT(SIGUSR1) | SIGNAL_BIT(SIGTERM) : 0;
    uint64_t blocked = ~0ull;
    if (signal_mask(SIGNAL_BLOCK, 0, &blocked) != 0 || blocked != want_blocked) {
        printf("signaltest sigstate%d: blocked %llx\n", which, (unsigned long long)blocked);
        return 1;
    }
    for (int sig = 1; sig <= SIGNAL_MAX; sig++) {
        struct signal_action a;
        if (signal_action(sig, NULL, &a) != 0)
            return 2;
        bool is_ignored = a.handler == SIGNAL_IGNORE;
        if (is_ignored != ((want_ignored & SIGNAL_BIT(sig)) != 0) ||
            (a.handler != SIGNAL_IGNORE && a.handler != SIGNAL_DEFAULT) || a.mask != 0 ||
            a.flags != 0) {
            printf("signaltest sigstate%d: signal %d's action %llx\n", which, sig,
                   (unsigned long long)a.handler);
            return 3;
        }
    }
    return 0;
}

/* One PROCESS_SPAWN of `signaltest MODE` from the request at `request`
 * (flags already set); the child's exit code, or the refusal. */
static int64_t spawn_raw(void *request, struct process_spawn *spawn, const char *mode)
{
    static const char *argv[3];
    argv[0] = "signaltest";
    argv[1] = mode;
    argv[2] = NULL;
    spawn->program = (uint64_t)(uintptr_t)"signaltest";
    spawn->argv = (uint64_t)(uintptr_t)argv;
    spawn->argc = 2;
    spawn->cwd = 0;
    for (int i = 0; i < 3; i++)
        spawn->std[i] = PIPE_SPAWN_INHERIT;
    spawn->uid = PROCESS_SPAWN_SAME_ACCOUNT;
    spawn->gid = PROCESS_SPAWN_SAME_ACCOUNT;
    struct process_spawned out;
    int64_t pid = syscall3(SYS_PROCESS, PROCESS_SPAWN, request, &out);
    if (pid < 0)
        return pid;
    handle_close(out.handle);
    int code = -1;
    if (wait_child(pid, &code) < 0)
        return -1000;
    return code;
}

static void test_spawn_signals(void)
{
    /* The parent ignores SIGUSR1 and blocks SIGUSR2: an older request
     * (no PROCESS_SPAWN_SIGNALS) still gets a child with neither. */
    CHECK(signal_ignore(SIGUSR1) == 0, "ignore SIGUSR1");
    uint64_t old_mask = 0;
    CHECK(signal_mask(SIGNAL_BLOCK, SIGNAL_BIT(SIGUSR2), &old_mask) == 0, "block SIGUSR2");

    /* An older request, 56 bytes at the very end of a page whose next
     * page isn't there: nothing past it is read. */
    int error = 0;
    uint8_t *pages = memory_map(2 * 4096, &error);
    CHECK(pages != NULL, "map two pages");
    if (pages != NULL) {
        CHECK(memory_unmap_range(pages + 4096, 4096) == 0, "unmap the second");
        struct process_spawn *old = (struct process_spawn *)(pages + 4096 - sizeof *old);
        memset(old, 0, sizeof *old);
        old->flags = 0;
        int64_t r = spawn_raw(old, old, "sigstate0");
        CHECK(r == 0, "an older 56-byte request: %ld", (long)r);
        /* The new flag on the same bytes: its request is longer, so the
         * missing page is a fault, nothing started. */
        struct process_spawn_sig *cut = (struct process_spawn_sig *)(pages + 4096 - 72);
        memset(cut, 0, 72);
        cut->env.spawn.flags = PROCESS_SPAWN_SIGNALS;
        r = spawn_raw(cut, &cut->env.spawn, "sigstate1");
        CHECK(r == -EFAULT, "a request cut short: %ld", (long)r);
        memory_unmap_range(pages, 4096);
    }
    /* An older request with an environment (what every program built
     * before K1242 sends): still nothing blocked or ignored. */
    struct process_spawn_env env;
    memset(&env, 0, sizeof env);
    env.spawn.flags = PROCESS_SPAWN_ENVIRONMENT;
    int64_t r = spawn_raw(&env, &env.spawn, "sigstate0");
    CHECK(r == 0, "an older request with an environment: %ld", (long)r);
    /* SYS_SPAWN too. */
    static const char *const s0[] = { "signaltest", "sigstate0" };
    int64_t pid = spawn("signaltest", s0, 2);
    int code = -1;
    CHECK(pid > 0 && wait_child(pid, &code) >= 0 && code == 0, "SYS_SPAWN: %d", code);

    /* The new request: the mask and the ignored set given, SIGKILL in the
     * mask dropped; every other signal at its default. */
    struct process_spawn_sig sig;
    memset(&sig, 0, sizeof sig);
    sig.env.spawn.flags = PROCESS_SPAWN_SIGNALS;
    sig.blocked = SIGNAL_BIT(SIGUSR2) | SIGNAL_BIT(SIGKILL);
    sig.ignored = SIGNAL_BIT(SIGUSR1) | SIGNAL_BIT(SIGTERM);
    r = spawn_raw(&sig, &sig.env.spawn, "sigstate1");
    CHECK(r == 0, "PROCESS_SPAWN_SIGNALS: %ld", (long)r);
    /* With an environment as well. */
    sig.env.spawn.flags = PROCESS_SPAWN_SIGNALS | PROCESS_SPAWN_ENVIRONMENT;
    r = spawn_raw(&sig, &sig.env.spawn, "sigstate1");
    CHECK(r == 0, "PROCESS_SPAWN_SIGNALS with an environment: %ld", (long)r);
    /* Refusals: SIGKILL can't be ignored; an unused environment is 0. */
    sig.env.spawn.flags = PROCESS_SPAWN_SIGNALS;
    sig.ignored = SIGNAL_BIT(SIGKILL);
    CHECK(spawn_raw(&sig, &sig.env.spawn, "sigstate1") == -EINVAL, "SIGKILL ignored");
    sig.ignored = 0;
    sig.env.envc = 1;
    CHECK(spawn_raw(&sig, &sig.env.spawn, "sigstate1") == -EINVAL, "an unused environment");

    signal_mask(SIGNAL_SETMASK, old_mask, NULL);
    signal_default(SIGUSR1);
}

static int helper(int argc, char **argv)
{
    const char *mode = argv[1];
    if (strcmp(mode, "sigstate0") == 0)
        return sigstate_main(0);
    if (strcmp(mode, "sigstate1") == 0)
        return sigstate_main(1);
    if (strcmp(mode, "printrelease") == 0)
        return print_at_release();
    if (strcmp(mode, "fgchild") == 0) {
        static const char *const sleeper[] = { "spin", "sleep" };
        int64_t g = spawn("spin", sleeper, 2);
        if (g < 0)
            return 2;
        int64_t r = syscall3(SYS_CONSOLE_MODE, CONSOLE_FOREGROUND_SET, (uint64_t)g, 0);
        int ignored = 0;
        kill(g);
        wait_child(g, &ignored);
        return r == -EPERM ? 0 : 1;
    }
    if (strcmp(mode, "fghand") == 0) {
        int wrong = 0;
        static const char *const child[] = { "signaltest", "fgchild" };
        int64_t c = spawn("signaltest", child, 2);
        int code = -1;
        if (c < 0 || wait_child(c, &code) < 0 || code != 0) {
            printf("signaltest fghand: a child handed the foreground on (%d)\n", code);
            wrong++;
        }
        static const char *const sleeper[] = { "spin", "sleep" };
        int64_t g = spawn("spin", sleeper, 2);
        if (g < 0)
            return wrong + 1;
        if (syscall3(SYS_CONSOLE_MODE, CONSOLE_FOREGROUND_SET, (uint64_t)g, 0) != 0) {
            printf("signaltest fghand: the holder couldn't hand it on\n");
            wrong++;
        }
        if (syscall3(SYS_CONSOLE_MODE, CONSOLE_FOREGROUND_SET, (uint64_t)getpid(), 0) != 0) {
            printf("signaltest fghand: couldn't take it back\n");
            wrong++;
        }
        kill(g);
        wait_child(g, &code);
        return wrong;
    }
    if (strcmp(mode, "suspendother") == 0 && argc > 2) {
        int64_t pid = 0;
        parse_int(argv[2], &pid);
        int64_t r = syscall3(SYS_SCHED, SCHED_SUSPEND, (uint64_t)pid, 0);
        if (r == 0)
            syscall3(SYS_SCHED, SCHED_RESUME, (uint64_t)pid, 0);
        return r == -EPERM ? 0 : 1;
    }
    if (strcmp(mode, "killme") == 0) {
        struct signal_action a = {
            .handler = (uint64_t)(uintptr_t)counting_handler,
            .restorer = (uint64_t)(uintptr_t)signal_restorer,
        };
        if (signal_action(SIGKILL, &a, NULL) != -EINVAL)
            return 1;
        signal_mask(SIGNAL_BLOCK, ~0ull, NULL);
        printf("ready\n");
        for (;;)
            sleep_ms(1000);
    }
    if (strcmp(mode, "selfusr1") == 0) {
        signal_send(getpid(), SIGUSR1);
        return 0;                       /* not reached */
    }
    if (strcmp(mode, "exit") == 0 && argc > 2) {
        int64_t code = 0;
        parse_int(argv[2], &code);
        return (int)code;
    }
    if (strcmp(mode, "termignore") == 0) {
        signal_handle(SIGTERM, term_handler, 0);
        printf("ready\n");
        for (;;)
            sleep_ms(1000);
    }
    if (strcmp(mode, "termclean") == 0) {
        signal_handle(SIGTERM, term_handler, 0);
        printf("ready\n");
        while (term_seen == 0)
            sleep_ms(1000);
        return 42;
    }
    if (strcmp(mode, "ctrlc") == 0) {
        signal_handle(SIGINT, term_handler, 0);
        printf("signaltest: press Ctrl+C\n");
        uint64_t start = uptime_ms();
        int reported = 0;
        while (term_seen < 2 && uptime_ms() - start < 20000) {
            sleep_ms(50);
            if (term_seen > reported) {
                reported = term_seen;
                printf("signaltest: caught SIGINT %d\n", reported);
            }
        }
        printf("signaltest: caught SIGINT %d, done\n", term_seen);
        return term_seen == 2 ? 0 : 1;
    }
    if (strcmp(mode, "stackoverflow") == 0 || strcmp(mode, "stacknoalt") == 0)
        return stack_overflow(mode[5] == 'o');
    if (strcmp(mode, "queueorder") == 0) {
        signal_handle(SIGUSR1, recording_handler, 0);
        signal_mask(SIGNAL_BLOCK, SIGNAL_BIT(SIGUSR1), NULL);
        signal_handle(SIGUSR2, usr2_flag_handler, 0);   /* the test waits for this */
        uint64_t start = uptime_ms();
        while (usr2_seen == 0 && uptime_ms() - start < 20000)
            sleep_ms(10);
        signal_mask(SIGNAL_UNBLOCK, SIGNAL_BIT(SIGUSR1), NULL);
        int n = seen_count, wrong = 0;
        for (int i = 0; i < n; i++)
            if (seen_pid[i] != 101 + i || seen_code[i] != SIGNAL_FROM_KERNEL)
                wrong++;
        printf("signaltest queueorder: %d SIGUSR1s, %d out of order\n", n, wrong);
        return wrong == 0 ? n : -1;
    }
    if (strcmp(mode, "blockall") == 0) {
        signal_mask(SIGNAL_BLOCK, ~0ull, NULL);
        signal_handle(SIGUSR2, usr2_flag_handler, 0);   /* the test waits for this */
        for (;;)
            sleep_ms(1000);
    }
    if (strcmp(mode, "reaporder") == 0 && argc > 2)
        return reap_order(argv[2]);
    if (strcmp(mode, "segvignored") == 0 || strcmp(mode, "segvtwice") == 0) {
        if (mode[4] == 'i')
            signal_ignore(SIGSEGV);
        else
            signal_handle(SIGSEGV, nested_fault_handler, 0);
        return *bad_pointer;
    }
    printf("signaltest: unknown mode '%s'\n", mode);
    return 2;
}

/* ---- faults become signals (K95) --------------------------------------- */

static volatile int fault_skip;         /* bytes the handler moves rip on  */
static volatile int fault_sig, fault_code, fault_vector;
static volatile uint32_t fault_flags;
static volatile uint64_t fault_address, fault_rip;

static void fault_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    fault_sig = sig;
    fault_code = info->code;
    fault_vector = info->status;
    fault_address = info->fault_address;
    fault_flags = info->fault_flags;
    fault_rip = context->rip;
    if (sig != SIGTRAP)                 /* a trap: rip is already past it */
        context->rip += (uint64_t)fault_skip;
    context->rax = 42;                  /* proof the handler's change sticks */
}

static void test_faults(void)
{
    CHECK(signal_handle(SIGSEGV, fault_handler, 0) == 0, "handle SIGSEGV");
    CHECK(signal_handle(SIGFPE, fault_handler, 0) == 0, "handle SIGFPE");
    CHECK(signal_handle(SIGILL, fault_handler, 0) == 0, "handle SIGILL");
    CHECK(signal_handle(SIGTRAP, fault_handler, 0) == 0, "handle SIGTRAP");

    /* A NULL pointer read: mov (%rax), %rax is 3 bytes (48 8b 00). */
    uint64_t rax = 0x10;
    fault_skip = 3;
    fault_sig = 0;
    __asm__ volatile (".byte 0x48, 0x8b, 0x00" : "+a"(rax) : : "memory");
    CHECK(fault_sig == SIGSEGV, "NULL read gave signal %d", fault_sig);
    CHECK(fault_code == SIGNAL_FROM_FAULT, "code %d", fault_code);
    CHECK(fault_vector == 14, "vector %d", fault_vector);
    CHECK(fault_address == 0x10, "address %lx", (unsigned long)fault_address);
    CHECK(rax == 42, "rax after the handler %lx", (unsigned long)rax);
    /* K1243: nothing is mapped there - no SIGNAL_FAULT_PROTECTION - and it
     * was a read of a page that isn't there. */
    CHECK(fault_flags == 0, "NULL read's flags %x", (unsigned)fault_flags);

    /* K1243: a write to a read-only page (present: it was read first) and
     * a read of a MEMORY_NONE one: a mapping is there that refuses the
     * access (SEGV_ACCERR); mov %rax, (%rdx) is 3 bytes (48 89 02). */
    int map_err = 0;
    volatile uint64_t *ro = memory_map_ex(NULL, 2 * 4096, MEMORY_READ | MEMORY_WRITE,
                                          MEMORY_PRIVATE | MEMORY_ANONYMOUS, -1, 0, &map_err);
    CHECK(ro != NULL, "map: %d", map_err);
    if (ro != NULL) {
        ro[0] = 1;
        ro[512] = 2;
        CHECK(memory_protect((void *)ro, 4096, MEMORY_READ) == 0, "protect read-only");
        CHECK(memory_protect((void *)(ro + 512), 4096, MEMORY_NONE) == 0, "protect none");
        CHECK(ro[0] == 1, "read-only page reads");
        rax = 7;
        fault_skip = 3;
        fault_sig = 0;
        __asm__ volatile (".byte 0x48, 0x89, 0x02" : "+a"(rax) : "d"(ro) : "memory");
        CHECK(fault_sig == SIGSEGV && fault_address == (uint64_t)(uintptr_t)ro,
              "read-only write: %d at %lx", fault_sig, (unsigned long)fault_address);
        CHECK(fault_flags == (SIGNAL_FAULT_PROTECTION | SIGNAL_FAULT_WRITE |
                              SIGNAL_FAULT_PRESENT),
              "read-only write's flags %x", (unsigned)fault_flags);
        rax = 0x10;
        fault_sig = 0;
        __asm__ volatile ("mov %%rdx, %%rax\n\t.byte 0x48, 0x8b, 0x00"
                          : "+a"(rax) : "d"(ro + 512) : "memory");
        CHECK(fault_sig == SIGSEGV && (fault_flags & SIGNAL_FAULT_PROTECTION) &&
              !(fault_flags & SIGNAL_FAULT_WRITE),
              "MEMORY_NONE read: %d flags %x", fault_sig, (unsigned)fault_flags);
        memory_unmap_range((void *)ro, 2 * 4096);
    }

    /* Divide by zero: div %rcx is 3 bytes (48 f7 f1). */
    rax = 1;
    uint64_t rdx = 0, rcx = 0;
    fault_sig = 0;
    __asm__ volatile (".byte 0x48, 0xf7, 0xf1" : "+a"(rax), "+d"(rdx) : "c"(rcx) : "cc");
    CHECK(fault_sig == SIGFPE && fault_vector == 0, "divide by zero: %d/%d", fault_sig,
          fault_vector);
    CHECK(rax == 42, "rax after SIGFPE %lx", (unsigned long)rax);

    /* An illegal instruction: ud2 (2 bytes). fault_address = the instruction. */
    rax = 0;
    fault_skip = 2;
    fault_sig = 0;
    __asm__ volatile ("ud2" : "+a"(rax) : : "memory");
    CHECK(fault_sig == SIGILL && fault_vector == 6, "ud2: %d/%d", fault_sig, fault_vector);
    CHECK(fault_address == fault_rip, "SIGILL address %lx rip %lx",
          (unsigned long)fault_address, (unsigned long)fault_rip);

    /* int3 is a trap: rip is already past it. (fault_skip = 1 only so that
     * a wrong #GP would move on instead of faulting forever.) */
    fault_skip = 1;
    fault_sig = 0;
    rax = 0;
    __asm__ volatile ("int3" : "+a"(rax) : : "memory");
    CHECK(fault_sig == SIGTRAP && fault_vector == 3, "int3: %d/%d", fault_sig, fault_vector);

    /* The mask is back after each handler: the same fault works twice. */
    rax = 0x20;
    fault_skip = 3;
    fault_sig = 0;
    __asm__ volatile (".byte 0x48, 0x8b, 0x00" : "+a"(rax) : : "memory");
    CHECK(fault_sig == SIGSEGV && rax == 42, "second NULL read: %d", fault_sig);

    signal_default(SIGSEGV);
    signal_default(SIGFPE);
    signal_default(SIGILL);
    signal_default(SIGTRAP);

    /* Ignored, or faulting again in its own handler: still a crash. */
    int code = run_child("segvignored", NULL);
    CHECK(code == EXIT_CRASHED(14), "segvignored ended with %d", code);
    code = run_child("segvtwice", NULL);
    CHECK(code == EXIT_CRASHED(14), "segvtwice ended with %d", code);
}

/* ---- SYS_HANDLE_WAIT with signals (K239, K245) ------------------------- */

static int64_t mask_now(void)
{
    uint64_t now = 0;
    signal_mask(SIGNAL_BLOCK, 0, &now);
    return (int64_t)now;
}

static void test_handle_wait_signals(void)
{
    main_thread = thread_self();
    int ends[2];
    CHECK(pipe_create(ends, 0) == 0, "pipe");
    struct handle_wait w = { ends[0], HANDLE_READABLE, 0, 0 };
    CHECK(signal_handle(SIGUSR1, counting_handler, 0) == 0, "signal_handle");
    CHECK(signal_mask(SIGNAL_SETMASK, SIGNAL_BIT(SIGUSR1), NULL) == 0, "block");

    /* The mask is swapped in with the wait: a signal sent BEFORE the
     * call, blocked until then, ends it at once (ppoll's race closed),
     * its handler runs, and the old mask is back afterwards. */
    handled[SIGUSR1] = 0;
    CHECK(signal_send(getpid(), SIGUSR1) == 0, "send");
    struct handle_wait_signals s = { 0, 0, 0, HANDLE_WAIT_SET_MASK, 0 };
    uint64_t start = uptime_ms();
    long r = handle_wait_signals(&w, 1, 5000, &s);
    CHECK(r == -EINTR, "a pending signal under the wait's mask gave %ld", r);
    CHECK(uptime_ms() - start < 3000, "the wait did not end at once");
    CHECK(handled[SIGUSR1] == 1, "the handler ran %d times", handled[SIGUSR1]);
    CHECK(mask_now() == (int64_t)SIGNAL_BIT(SIGUSR1), "mask after: %lx",
          (unsigned long)mask_now());

    /* ... and one sent during the wait. */
    handled[SIGUSR1] = 0;
    struct poke poke = { .delay_ms = 50, .sig = SIGUSR1, .futex = NULL, .pipe_write = -1 };
    thread_t t = poke_main(&poke);
    start = uptime_ms();
    r = handle_wait_signals(&w, 1, 5000, &s);
    thread_join(t, NULL);
    CHECK(r == -EINTR, "a signal during the wait gave %ld", r);
    CHECK(uptime_ms() - start < 3000, "the wait was not cut short");
    CHECK(handled[SIGUSR1] == 1, "the handler ran %d times", handled[SIGUSR1]);
    CHECK(mask_now() == (int64_t)SIGNAL_BIT(SIGUSR1), "mask after: %lx",
          (unsigned long)mask_now());

    /* Ready with no signal: the old mask is back at once. */
    CHECK(file_write(ends[1], "x", 1) == 1, "write");
    r = handle_wait_signals(&w, 1, 5000, &s);
    CHECK(r == 1 && (w.ready & HANDLE_READABLE), "ready gave %ld", r);
    CHECK(mask_now() == (int64_t)SIGNAL_BIT(SIGUSR1), "mask after a ready wait");
    char byte;
    CHECK(file_read(ends[0], &byte, 1) == 1, "read");

    /* A watched signal ends the wait while it stays blocked and pending:
     * not delivered, not taken; with no entries at all. */
    handled[SIGUSR1] = 0;
    t = poke_main(&poke);
    struct handle_wait_signals watch = { 0, SIGNAL_BIT(SIGUSR1), 0, 0, 0 };
    start = uptime_ms();
    r = handle_wait_signals(NULL, 0, 5000, &watch);
    thread_join(t, NULL);
    CHECK(r == 0, "a watched signal gave %ld", r);
    CHECK(uptime_ms() - start < 3000, "the watched signal did not end the wait");
    CHECK(watch.pending == SIGNAL_BIT(SIGUSR1), "pending %lx", (unsigned long)watch.pending);
    CHECK(handled[SIGUSR1] == 0, "a blocked signal's handler ran");
    uint64_t pending = 0;
    CHECK(signal_pending(&pending) == 0 && (pending & SIGNAL_BIT(SIGUSR1)), "not pending");
    /* Pending already: the next wait ends at once, with the entries. */
    r = handle_wait_signals(&w, 1, 5000, &watch);
    CHECK(r == 0 && watch.pending == SIGNAL_BIT(SIGUSR1), "again: %ld", r);
    CHECK(signal_mask(SIGNAL_UNBLOCK, SIGNAL_BIT(SIGUSR1), NULL) == 0, "unblock");
    CHECK(handled[SIGUSR1] == 1, "delivered %d times on unblock", handled[SIGUSR1]);

    /* No signal: a timeout, pending 0. */
    watch.pending = ~0ull;
    start = uptime_ms();
    r = handle_wait_signals(NULL, 0, 30, &watch);
    CHECK(r == 0 && watch.pending == 0, "timeout: %ld, pending %lx", r,
          (unsigned long)watch.pending);
    CHECK(uptime_ms() - start >= 30, "the timeout was short");

    /* Refusals. */
    struct handle_wait_signals bad = { 0, 0, 0, 2, 0 };
    CHECK(handle_wait_signals(&w, 1, 0, &bad) == -EINVAL, "unknown flag");
    bad.flags = 0;
    bad.reserved = 1;
    CHECK(handle_wait_signals(&w, 1, 0, &bad) == -EINVAL, "reserved");
    CHECK(handle_wait(NULL, 0, 0) == -EINVAL, "no entries, no signals");
    CHECK(handle_wait_signals(&w, 1, 0, (struct handle_wait_signals *)8) == -EFAULT,
          "a bad pointer");
    CHECK(signal_mask(SIGNAL_SETMASK, 0, NULL) == 0, "clear the mask");
    CHECK(signal_default(SIGUSR1) == 0, "back to the default");
    handle_close(ends[0]);
    handle_close(ends[1]);
}

int main(int argc, char **argv)
{
    if (argc > 1)
        return helper(argc, argv);

    test_handler_runs();
    test_registers_survive();
    test_forged_fpu_image();
    test_mask();
    test_eintr_and_restart();
    test_requeued_wait_interrupted();
    test_restart_as_another_call();
    test_children();
    test_refusals();
    test_faults();
    test_queue();
    test_alt_stack();
    test_handle_wait_signals();
    test_spawn_signals();

    if (failures == 0)
        printf("signaltest: all passed\n");
    return failures;
}
