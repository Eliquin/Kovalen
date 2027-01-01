/*
 * spinlock_test.c - tests for sync/spinlock.h: locking, interrupts, and
 * the deadlock watchdog's option and report (G2c), and first come, first
 * served (the ticket lock, K864).
 */
#include "sync/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "boot/boot_info.h"
#include "lib/format.h"
#include "lib/string.h"
#include "sched/thread.h"
#include "arch/x86_64/smp.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"
#include "test/ktest.h"

KTEST(spinlock_lock_and_unlock)
{
    struct spinlock lock = SPINLOCK_INIT("test");
    KCHECK(!spin_is_locked(&lock));
    spin_lock(&lock);
    KCHECK(spin_is_locked(&lock));
    spin_unlock(&lock);
    KCHECK(!spin_is_locked(&lock));
}

KTEST(spinlock_irqsave_restores_interrupt_state)
{
    struct spinlock lock = SPINLOCK_INIT("test");

    /* Tests run with interrupts enabled. */
    KCHECK(interrupts_enabled());

    uint64_t flags = spin_lock_irqsave(&lock);
    KCHECK(!interrupts_enabled());          /* off while locked */
    spin_unlock_irqrestore(&lock, flags);
    KCHECK(interrupts_enabled());           /* back on afterwards */

    /* Nested: an inner lock must NOT turn interrupts back on while the
     * outer one is still held. */
    struct spinlock inner = SPINLOCK_INIT("inner");
    uint64_t outer_flags = spin_lock_irqsave(&lock);
    uint64_t inner_flags = spin_lock_irqsave(&inner);
    spin_unlock_irqrestore(&inner, inner_flags);
    KCHECK(!interrupts_enabled());
    spin_unlock_irqrestore(&lock, outer_flags);
    KCHECK(interrupts_enabled());
}

/* G2c: `spinlock_timeout=N` - whole seconds, bounded; anything else is
 * refused (spinlock_watchdog_configure then keeps 5 s and says so). */
KTEST(spinlock_timeout_option_is_parsed_and_bounded)
{
    uint32_t s = 77;
    KCHECK(spinlock_timeout_parse("5", &s) && s == 5);
    KCHECK(spinlock_timeout_parse("1", &s) && s == SPINLOCK_TIMEOUT_MIN_S);
    KCHECK(spinlock_timeout_parse("300", &s) && s == SPINLOCK_TIMEOUT_MAX_S);
    KCHECK(spinlock_timeout_parse("030", &s) && s == 30);
    s = 77;
    static const char *const refused[] = {
        "", "0", "301", "1000", "99999999999999999999999", "-1", "5s", " 5", "5 ",
        "0x10", "+5", "1.5",
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++)
        KCHECK(!spinlock_timeout_parse(refused[i], &s));
    KCHECK_EQ(s, 77);                       /* untouched when refused */
    KCHECK(!spinlock_timeout_parse(NULL, &s));

    /* The value on a command line (boot/boot_info.h). */
    char v[16];
    KCHECK(boot_cmdline_value("quiet spinlock_timeout=30 nvme=ro", "spinlock_timeout", v,
                              sizeof v));
    KCHECK(strcmp(v, "30") == 0);
    KCHECK(boot_cmdline_value("spinlock_timeout=", "spinlock_timeout", v, sizeof v));
    KCHECK(strcmp(v, "") == 0);
    KCHECK(!boot_cmdline_value("spinlock_timeout spinlock_timeouts=3", "spinlock_timeout", v,
                               sizeof v));
    KCHECK(!boot_cmdline_value("xspinlock_timeout=3", "spinlock_timeout", v, sizeof v));
    KCHECK(boot_cmdline_value("spinlock_timeout=7 spinlock_timeout=9", "spinlock_timeout", v,
                              sizeof v) && strcmp(v, "7") == 0);   /* the first */
    /* Too long: cut to fit, and then refused by its form. */
    KCHECK(boot_cmdline_value("spinlock_timeout=0000000000000000005", "spinlock_timeout", v,
                              sizeof v));
    KCHECK_EQ(strlen(v), sizeof v - 1);
    KCHECK(!spinlock_timeout_parse(v, &s));

    /* configure: a refused value keeps the default; the limit in effect
     * comes back. Restored to what this boot had at the end. */
    uint32_t had = spinlock_timeout_seconds();
    KCHECK_EQ(spinlock_watchdog_configure("12"), 12);
    KCHECK_EQ(spinlock_timeout_seconds(), 12);
    KCHECK_EQ(spinlock_watchdog_configure("0"), SPINLOCK_TIMEOUT_DEFAULT_S);
    KCHECK_EQ(spinlock_watchdog_configure(NULL), SPINLOCK_TIMEOUT_DEFAULT_S);
    char back[16];
    ksnprintf(back, sizeof back, "%u", had);
    KCHECK_EQ(spinlock_watchdog_configure(back), had);
}

/* K460: the option takes effect from the real boot command line, not
 * only through spinlock_watchdog_configure() called by a test. Every test
 * image boots with "spinlock_timeout=6" (tests/limine-test.conf; 6 so it
 * differs from the 5 s default), which kmain read before the other CPUs
 * started (step_interrupt_controller_and_timer in kernel.c). The value is
 * parsed here on its own and must be the limit in effect. (The configure
 * test above changes the limit, but puts the boot's value back.) */
KTEST(spinlock_timeout_given_at_boot_is_the_limit_in_effect)
{
    char v[16];
    bool given = boot_cmdline_value(boot_info()->cmdline, "spinlock_timeout", v, sizeof v);
    KCHECK(given);                      /* tests/limine-test.conf sets it */
    if (!given)
        return;
    uint32_t want = 0;
    KCHECK(spinlock_timeout_parse(v, &want));
    KCHECK_EQ(spinlock_timeout_seconds(), want);
}

/* G2c: the deadlock report says how long, how many spins, who holds it -
 * "not recorded (changing hands)" for 0, never "free" - and names the
 * one-CPU, same-CPU and timeout cases apart. Text only: nothing panics. */
KTEST(spinlock_deadlock_report_names_holder_wait_and_case)
{
    char t[320];
    spinlock_stuck_describe(t, sizeof t, "disk queue", 3, 0, 5004, 123456,
                            SPIN_STUCK_TIME, 5);
    KCHECK(strstr(t, "spinlock 'disk queue'") != NULL);
    KCHECK(strstr(t, "held by CPU 2") != NULL);
    KCHECK(strstr(t, "spinlock_timeout=5 s") != NULL);
    KCHECK(strstr(t, "several CPUs") != NULL);
    KCHECK(strstr(t, "waited 5004 ms") != NULL);
    KCHECK(strstr(t, "123456 spins") != NULL);
    KCHECK(strstr(t, "this very CPU") == NULL);
    KCHECK(strncmp(t, "likely deadlock:", 16) == 0);  /* a timeout: not certain */

    spinlock_stuck_describe(t, sizeof t, "disk queue", 0, 0, 6000, 99, SPIN_STUCK_TIME, 5);
    KCHECK(strstr(t, "holder not recorded (changing hands)") != NULL);
    KCHECK(strstr(t, "free") == NULL);

    spinlock_stuck_describe(t, sizeof t, "sched", 2, 1, 1, 4096, SPIN_STUCK_SAME_CPU, 5);
    KCHECK(strstr(t, "held by this very CPU 1") != NULL);
    KCHECK(strstr(t, "taken twice") != NULL);
    KCHECK(strstr(t, "waited 1 ms") != NULL);
    KCHECK(strstr(t, "spinlock_timeout") == NULL);  /* not a timeout */
    KCHECK(strncmp(t, "deadlock:", 9) == 0);         /* certain */

    spinlock_stuck_describe(t, sizeof t, "console", 1, 0, 40, 16781312,
                            SPIN_STUCK_SINGLE_CPU, 5);
    KCHECK(strstr(t, "only one CPU runs") != NULL);
    KCHECK(strstr(t, "held by this very CPU 0") != NULL);
    KCHECK(strstr(t, "16781312 spins") != NULL);
    KCHECK(strncmp(t, "deadlock:", 9) == 0);
    KCHECK(strstr(t, "spinlock_timeout") == NULL);

    spinlock_stuck_describe(t, sizeof t, NULL, 5, 0, 2, 1ull << 34, SPIN_STUCK_SPINS, 30);
    KCHECK(strstr(t, "'(unnamed)'") != NULL);
    KCHECK(strstr(t, "held by CPU 4") != NULL);
    KCHECK(strstr(t, "timer stuck") != NULL);
    KCHECK(strncmp(t, "likely deadlock:", 16) == 0);
    KCHECK(strstr(t, "spinlock_timeout=30 s") != NULL);

    /* Cut to fit, always terminated; the length kept comes back. */
    char small[24];
    size_t n = spinlock_stuck_describe(small, sizeof small, "x", 1, 0, 1, 1,
                                       SPIN_STUCK_TIME, 5);
    KCHECK_EQ(n, sizeof small - 1);
    KCHECK_EQ(strlen(small), sizeof small - 1);
}

/* ------------------------------------------- first come, first served -- */

/*
 * K864: waiters are served in the order they drew their tickets. The
 * test holds a lock; waiter A lines up (spin_waiters shows 1), then
 * waiter B (2); then the test lets go. A must get it before B - every
 * round. The old test-and-test-and-set lock gave it to whichever CPU won
 * the race, so over FAIR_ROUNDS rounds B came first in about half.
 * Needs three CPUs: the holder and both waiters spin at once (a waiter
 * spins with preemption off, so two on one CPU would wait for each other).
 */
#define FAIR_ROUNDS     20
#define FAIR_WAIT_MS    5000

static struct spinlock fair_lock = SPINLOCK_INIT("fairness test");
static volatile uint32_t fair_go[2];        /* the test lets waiter i line up */
static uint32_t fair_order[2];              /* who got it first, second     */
static uint32_t fair_served;                /* fair_lock                     */

static int fair_waiter(void *arg)
{
    uint32_t me = (uint32_t)(uintptr_t)arg;
    while (!__atomic_load_n(&fair_go[me], __ATOMIC_ACQUIRE))
        thread_yield();
    spin_lock(&fair_lock);
    fair_order[fair_served++] = me;
    spin_unlock(&fair_lock);
    return 0;
}

/* Spin (holding fair_lock, preemption off) until `n` wait in line. */
static bool fair_wait_for_line(uint32_t n)
{
    uint64_t until = timer_uptime_ns() + FAIR_WAIT_MS * 1000000ull;
    while (spin_waiters(&fair_lock) < n) {
        if (timer_uptime_ns() > until)
            return false;
        cpu_relax();
    }
    return true;
}

KTEST(spinlock_waiters_are_served_first_come_first_served)
{
    if (!smp_active() || cpu_count() < 3) {
        kprintf("  (fewer than 3 CPUs: the ticket order is checked on 4)\n");
        return;
    }
    /* Tickets for this test, whatever the boot chose (under QEMU the
     * default is test-and-set: spinlock.h, UNDER A HYPERVISOR). */
    bool was = spinlock_set_tickets_for_tests(true);
    uint32_t in_order = 0;
    for (int round = 0; round < FAIR_ROUNDS; round++) {
        fair_go[0] = fair_go[1] = 0;
        fair_served = 0;
        struct thread *a = thread_create("fair A", fair_waiter, (void *)(uintptr_t)0);
        struct thread *b = thread_create("fair B", fair_waiter, (void *)(uintptr_t)1);
        KCHECK(a != NULL && b != NULL);
        if (a == NULL || b == NULL) {
            __atomic_store_n(&fair_go[0], 1, __ATOMIC_RELEASE);
            __atomic_store_n(&fair_go[1], 1, __ATOMIC_RELEASE);
            if (a != NULL)
                thread_join(a);
            if (b != NULL)
                thread_join(b);
            spinlock_set_tickets_for_tests(was);
            return;
        }
        spin_lock(&fair_lock);
        KCHECK(spin_is_locked(&fair_lock));
        KCHECK_EQ(spin_waiters(&fair_lock), 0u);
        __atomic_store_n(&fair_go[0], 1, __ATOMIC_RELEASE);
        bool lined_a = fair_wait_for_line(1);
        __atomic_store_n(&fair_go[1], 1, __ATOMIC_RELEASE);
        bool lined_b = lined_a && fair_wait_for_line(2);
        spin_unlock(&fair_lock);
        thread_join(a);
        thread_join(b);
        KCHECK(lined_a && lined_b);
        KCHECK_EQ(fair_served, 2u);
        if (!lined_a || !lined_b) {
            spinlock_set_tickets_for_tests(was);
            return;
        }
        in_order += fair_order[0] == 0 && fair_order[1] == 1;
    }
    spinlock_set_tickets_for_tests(was);
    KCHECK_EQ(in_order, (uint32_t)FAIR_ROUNDS);
    KCHECK(!spin_is_locked(&fair_lock));
}

/* K864 (review): a test-and-set waiter caught by a switch to tickets
 * draws a ticket and waits in line. Without that it waited for the lock
 * to be free, which with tickets it is only between two queued holders:
 * under steady use it starved and tripped the deadlock report. The test
 * holds the lock in test-and-set mode, lets waiter A start its wait,
 * switches to tickets and expects A in line (spin_waiters 1) within the
 * time limit; then lets go and A gets the lock. Needs two CPUs. */
KTEST(spinlock_a_test_and_set_waiter_queues_after_a_switch_to_tickets)
{
    if (!smp_active() || cpu_count() < 2) {
        kprintf("  (one CPU: the mode switch is checked on 4)\n");
        return;
    }
    bool was = spinlock_set_tickets_for_tests(false);
    fair_go[0] = fair_go[1] = 0;
    fair_served = 0;
    struct thread *a = thread_create("switch A", fair_waiter, (void *)(uintptr_t)0);
    KCHECK(a != NULL);
    if (a == NULL) {
        spinlock_set_tickets_for_tests(was);
        return;
    }
    spin_lock(&fair_lock);
    __atomic_store_n(&fair_go[0], 1, __ATOMIC_RELEASE);
    /* Give A time to reach its test-and-set wait (it draws no ticket, so
     * spin_waiters stays 0 meanwhile). */
    uint64_t settle = timer_uptime_ns() + 50 * 1000000ull;
    while (timer_uptime_ns() < settle)
        cpu_relax();
    KCHECK_EQ(spin_waiters(&fair_lock), 0u);
    spinlock_set_tickets_for_tests(true);
    bool lined = fair_wait_for_line(1);
    spin_unlock(&fair_lock);
    thread_join(a);
    spinlock_set_tickets_for_tests(was);
    KCHECK(lined);
    KCHECK_EQ(fair_served, 1u);
    KCHECK(!spin_is_locked(&fair_lock));
}

/* K864 (review): a waiter in line keeps interrupts off until the lock is
 * its own, even when spin_lock was called with them on (spinlock.h, A
 * WAITER IS NOT INTERRUPTED). The waiter counts its CPU's local timer
 * interrupts across a 100 ms wait: at 1000 Hz dozens arrive if interrupts
 * are on; with them off at most the one held pending comes in as they go
 * back on. Needs two CPUs. */
static volatile uint64_t quiet_ticks = UINT64_MAX;
static volatile bool quiet_irqs_on;

static int quiet_waiter(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&fair_go[0], __ATOMIC_ACQUIRE))
        thread_yield();
    preempt_disable();                      /* the same CPU's count throughout */
    quiet_irqs_on = interrupts_enabled();
    uint64_t before = this_cpu()->timer_ticks;
    spin_lock(&fair_lock);
    uint64_t after = this_cpu()->timer_ticks;
    spin_unlock(&fair_lock);
    preempt_enable();
    __atomic_store_n(&quiet_ticks, after - before, __ATOMIC_RELEASE);
    return 0;
}

KTEST(spinlock_a_waiter_in_line_takes_no_interrupts)
{
    if (!smp_active() || cpu_count() < 2) {
        kprintf("  (one CPU: checked on 4)\n");
        return;
    }
    bool was = spinlock_set_tickets_for_tests(true);
    fair_go[0] = 0;
    quiet_ticks = UINT64_MAX;
    struct thread *w = thread_create("quiet waiter", quiet_waiter, NULL);
    KCHECK(w != NULL);
    if (w == NULL) {
        spinlock_set_tickets_for_tests(was);
        return;
    }
    spin_lock(&fair_lock);
    __atomic_store_n(&fair_go[0], 1, __ATOMIC_RELEASE);
    bool lined = fair_wait_for_line(1);
    uint64_t until = timer_uptime_ns() + 100 * 1000000ull;
    while (lined && timer_uptime_ns() < until)
        cpu_relax();
    spin_unlock(&fair_lock);
    thread_join(w);
    spinlock_set_tickets_for_tests(was);
    KCHECK(lined);
    KCHECK(quiet_irqs_on);                  /* it called spin_lock with them on */
    uint64_t ticks = __atomic_load_n(&quiet_ticks, __ATOMIC_ACQUIRE);
    kprintf("  (timer interrupts taken while in line: %lu)\n", (unsigned long)ticks);
    KCHECK(ticks <= 1);
}

/* K864: the ticket word's edges - a trylock draws no ticket and fails on
 * a held lock, the halves wrap past 0xFFFF without touching each other,
 * and zeroed memory is a free lock. */
KTEST(spinlock_tickets_wrap_and_trylock_draws_none)
{
    struct spinlock lock = SPINLOCK_INIT("ticket edges");
    KCHECK(spin_trylock(&lock));
    KCHECK(!spin_trylock(&lock));           /* held: refused, nothing drawn */
    KCHECK_EQ(lock.next, 1u);
    KCHECK_EQ(spin_waiters(&lock), 0u);
    spin_unlock(&lock);
    KCHECK(!spin_is_locked(&lock));
    /* Just before the wrap: owner == next == 0xFFFF. */
    lock.word = 0xFFFFu | (0xFFFFu << 16);
    KCHECK(!spin_is_locked(&lock));
    spin_lock(&lock);
    KCHECK(spin_is_locked(&lock));
    KCHECK_EQ(lock.next, 0u);               /* wrapped, owner untouched */
    KCHECK_EQ(lock.owner, 0xFFFFu);
    spin_unlock(&lock);
    KCHECK_EQ(lock.owner, 0u);
    KCHECK(!spin_is_locked(&lock));
    KCHECK(spin_trylock(&lock));            /* and again across the wrap */
    spin_unlock(&lock);
    struct spinlock zeroed;
    memset(&zeroed, 0, sizeof zeroed);
    KCHECK(!spin_is_locked(&zeroed));
    KCHECK(spin_trylock(&zeroed));
    spin_unlock(&zeroed);
}

/* K864: the two modes (spinlock.h, UNDER A HYPERVISOR) exclude each other
 * even mixed: threads count under one lock while the test flips the mode
 * back and forth; not one increment may be lost. And the boot option's
 * words. */
#define MIX_THREADS 3
#define MIX_ROUNDS  200000

static struct spinlock mix_lock = SPINLOCK_INIT("mixed modes test");
static uint64_t mix_count;                  /* mix_lock, plain on purpose */
static volatile uint32_t mix_done;

static int mix_counter(void *arg)
{
    (void)arg;
    for (int i = 0; i < MIX_ROUNDS; i++) {
        spin_lock(&mix_lock);
        uint64_t v = mix_count;             /* read, then write: a lost one shows */
        cpu_relax();
        mix_count = v + 1;
        spin_unlock(&mix_lock);
    }
    __atomic_add_fetch(&mix_done, 1, __ATOMIC_RELEASE);
    return 0;
}

KTEST(spinlock_tickets_and_test_and_set_exclude_each_other_mixed)
{
    bool was = spin_tickets;
    mix_count = 0;
    mix_done = 0;
    struct thread *t[MIX_THREADS];
    int started = 0;
    for (int i = 0; i < MIX_THREADS; i++) {
        t[i] = thread_create("mixed modes", mix_counter, NULL);
        started += t[i] != NULL;
    }
    KCHECK_EQ(started, MIX_THREADS);
    for (uint32_t flips = 0; __atomic_load_n(&mix_done, __ATOMIC_ACQUIRE) < (uint32_t)started;
         flips++) {
        spinlock_set_tickets_for_tests((flips & 1) != 0);
        thread_yield();
    }
    spinlock_set_tickets_for_tests(was);
    for (int i = 0; i < MIX_THREADS; i++)
        if (t[i] != NULL)
            thread_join(t[i]);
    KCHECK_EQ(mix_count, (uint64_t)started * MIX_ROUNDS);
    KCHECK(!spin_is_locked(&mix_lock));

    /* The option: "ticket", "tas", anything else refused (then by CPUID). */
    bool m = false;
    KCHECK(spinlock_mode_parse("ticket", &m) && m);
    KCHECK(spinlock_mode_parse("tas", &m) && !m);
    m = true;
    KCHECK(!spinlock_mode_parse("fair", &m) && m);
    KCHECK(!spinlock_mode_parse("", &m) && !spinlock_mode_parse("Ticket", &m));
    KCHECK(!spinlock_mode_parse(NULL, &m) && m);
    KCHECK(spinlock_mode_configure("ticket"));
    KCHECK(!spinlock_mode_configure("tas"));
    uint32_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    KCHECK_EQ(spinlock_mode_configure("fair"), (c & (1u << 31)) == 0);
    KCHECK_EQ(spinlock_mode_configure(NULL), (c & (1u << 31)) == 0);
    spinlock_set_tickets_for_tests(was);
}

/* SYNC-01 (outside review, 1 January 2027): no ticket is drawn before the
 * slow path turns interrupts off. The old fast path drew its ticket with
 * a fetch-add and only then called the slow path, so an interrupt landing
 * in between found a CPU already in line - the deadlock of spinlock.h's A
 * WAITER IS NOT INTERRUPTED, open for a few instructions:
 *   - CPU A calls spin_lock(M) with interrupts on; M is held (by this
 *     test), so A goes to the slow path;
 *   - in the window (spin_test_window_hook plays the interrupt) A's
 *     "handler" needs lock N;
 *   - CPU B holds N (irqsave) and lines up for M;
 *   - M is released. If A drew a ticket before the window, M goes to A,
 *     who can't run until its handler gets N, which B holds while waiting
 *     behind A: a deadlock. With no ticket drawn, M goes to B, B lets N
 *     go, the handler gets it.
 * The handler tries N for 2 s (the deadlock, had it been real, would last
 * for ever; here the handler gives up, so everything unwinds and the test
 * can report; 2 s, not less, so a stalled virtual CPU under host load
 * can't fail the fixed code). Needs three CPUs: this test holding M, A and B. */
static struct spinlock win_m = SPINLOCK_INIT("window test M");
static struct spinlock win_n = SPINLOCK_INIT("window test N");
static volatile uint32_t win_armed, win_go, win_in_window, win_b_queued, win_b_done;
static volatile int win_handler_got_n;      /* -1 not run, 0 gave up, 1 got N */
static volatile bool win_a_irqs_on;

#define WIN_HANDLER_MS  2000u
#define WIN_WAIT_MS     4000u

static bool win_wait_flag(volatile uint32_t *flag)
{
    uint64_t until = timer_uptime_ns() + WIN_WAIT_MS * 1000000ull;
    while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE)) {
        if (timer_uptime_ns() > until)
            return false;
        cpu_relax();
    }
    return true;
}

/* Plays an interrupt handler landing on CPU A in the window. */
static void win_handler(struct spinlock *lock)
{
    if (lock != &win_m || !__atomic_exchange_n(&win_armed, 0, __ATOMIC_ACQ_REL))
        return;                             /* only A's first slow path */
    __atomic_store_n(&win_in_window, 1, __ATOMIC_RELEASE);
    if (!win_wait_flag(&win_b_queued)) {
        win_handler_got_n = 0;
        return;
    }
    uint64_t until = timer_uptime_ns() + WIN_HANDLER_MS * 1000000ull;
    while (!raw_spin_trylock(&win_n)) {
        if (timer_uptime_ns() > until) {
            win_handler_got_n = 0;          /* B waits behind A's ticket */
            return;
        }
        cpu_relax();
    }
    raw_spin_unlock(&win_n);
    win_handler_got_n = 1;
}

static int win_thread_a(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&win_go, __ATOMIC_ACQUIRE))
        thread_yield();
    win_a_irqs_on = interrupts_enabled();
    spin_lock(&win_m);                      /* held: the slow path, the window */
    spin_unlock(&win_m);
    return 0;
}

static int win_thread_b(void *arg)
{
    (void)arg;
    uint64_t give_up = timer_uptime_ns() + WIN_WAIT_MS * 1000000ull;
    while (!__atomic_load_n(&win_in_window, __ATOMIC_ACQUIRE)) {
        if (timer_uptime_ns() > give_up)
            return 0;
        thread_yield();                     /* holds nothing yet: may move */
    }
    uint64_t flags = spin_lock_irqsave(&win_n);
    __atomic_store_n(&win_b_queued, 1, __ATOMIC_RELEASE);
    spin_lock(&win_m);                      /* lines up for M, holding N */
    spin_unlock(&win_m);
    spin_unlock_irqrestore(&win_n, flags);
    __atomic_store_n(&win_b_done, 1, __ATOMIC_RELEASE);
    return 0;
}

KTEST(spinlock_an_interrupt_before_the_wait_finds_no_ticket_in_line)
{
    if (!smp_active() || cpu_count() < 3) {
        kprintf("  (fewer than 3 CPUs: checked on 4)\n");
        return;
    }
    bool was = spinlock_set_tickets_for_tests(true);
    win_armed = 1;
    win_go = win_in_window = win_b_queued = win_b_done = 0;
    win_handler_got_n = -1;
    __atomic_store_n(&spin_test_window_hook, win_handler, __ATOMIC_RELEASE);

    /* Both made before M is taken (the fairness tests' order): a thread
     * never waits to start on this CPU while it spins with M held. */
    struct thread *a = thread_create("window A", win_thread_a, NULL);
    struct thread *b = a != NULL ? thread_create("window B", win_thread_b, NULL) : NULL;
    KCHECK(a != NULL && b != NULL);
    spin_lock(&win_m);
    __atomic_store_n(&win_go, 1, __ATOMIC_RELEASE);
    bool queued = a != NULL && b != NULL && win_wait_flag(&win_b_queued);
    /* Let B draw its ticket (nanoseconds after the flag) before M goes. */
    uint64_t until = timer_uptime_ns() + 20 * 1000000ull;
    while (queued && timer_uptime_ns() < until)
        cpu_relax();
    spin_unlock(&win_m);
    if (a != NULL)
        thread_join(a);
    if (b != NULL)
        thread_join(b);
    __atomic_store_n(&spin_test_window_hook, NULL, __ATOMIC_RELEASE);
    spinlock_set_tickets_for_tests(was);

    KCHECK(queued);
    KCHECK(win_a_irqs_on);                  /* A called spin_lock with them on */
    KCHECK_EQ(win_handler_got_n, 1);        /* 0: A was in line before the window */
    KCHECK(win_b_done);
    KCHECK(!spin_is_locked(&win_m) && !spin_is_locked(&win_n));
}
