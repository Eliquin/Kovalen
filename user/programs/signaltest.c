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
 *
 * With no argument it runs all of these; exit code = failed checks. The
 * other modes are helpers for the tests above and for the kernel tests
 * (proc/signal_test.c) and termtest:
 *   killme      catch and block SIGKILL (both refused), say "ready", wait
 *   selfusr1    send itself SIGUSR1 with no handler (ends the program)
 *   exit N      exit with code N at once
 *   termignore  handle SIGTERM by doing nothing; wait forever
 *   termclean   on SIGTERM, leave the main loop and exit with 42
 *   ctrlc       catch SIGINT twice, then exit 0 (termtest presses Ctrl+C)
 *   segvignored ignore SIGSEGV, then read address 0 (must still crash)
 *   segvtwice   a SIGSEGV handler that itself reads address 0 (crashes)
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
    /* Unblocking delivers it as the call returns - once (not queued). */
    CHECK(signal_mask(SIGNAL_UNBLOCK, SIGNAL_BIT(SIGUSR1), NULL) == 0, "unblock");
    CHECK(handled[SIGUSR1] == 1, "after unblocking it ran %d times", handled[SIGUSR1]);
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

/* ---- helper modes ------------------------------------------------------ */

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

static int helper(int argc, char **argv)
{
    const char *mode = argv[1];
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
static volatile uint64_t fault_address, fault_rip;

static void fault_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    fault_sig = sig;
    fault_code = info->code;
    fault_vector = info->status;
    fault_address = info->fault_address;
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

int main(int argc, char **argv)
{
    if (argc > 1)
        return helper(argc, argv);

    test_handler_runs();
    test_registers_survive();
    test_forged_fpu_image();
    test_mask();
    test_eintr_and_restart();
    test_children();
    test_refusals();
    test_faults();

    if (failures == 0)
        printf("signaltest: all passed\n");
    return failures;
}
