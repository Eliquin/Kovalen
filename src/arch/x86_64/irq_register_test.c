/*
 * irq_register_test.c - an IRQ line goes to one exclusive handler or to
 * shared ones, never both, even when two drivers ask at the same moment
 * (K876: irq_register used to check the line outside the handlers' lock,
 * so a shared registration between its check and its claim slipped
 * through, and both owned the line).
 *
 * The tests use a line nobody holds (the first of the ISA lines that
 * irq_try_register accepts) with handlers that claim nothing, and give it
 * back at the end.
 */
#include "test/ktest.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/smp.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "arch/x86_64/cpu.h"

static void exclusive_handler(struct interrupt_frame *frame)
{
    (void)frame;
}

static bool shared_handler(void *context)
{
    (void)context;
    return false;
}

/* A line without any handler, taken with exclusive_handler; -1 if none.
 * 2 is the cascade; 3-7 are ISA lines a PC rarely wires to anything. */
static int take_free_line(void)
{
    static const int candidates[] = { 3, 4, 5, 6, 7, 15, 14, 13 };
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++)
        if (irq_try_register(candidates[i], exclusive_handler) == 0)
            return candidates[i];
    return -1;
}

KTEST(an_irq_line_is_exclusive_or_shared_never_both)
{
    int line = take_free_line();
    KCHECK(line >= 0);
    if (line < 0)
        return;
    int x = 0;
    KCHECK_EQ(irq_register_shared(line, shared_handler, &x), -EBUSY);
    KCHECK_EQ(irq_try_register(line, exclusive_handler), -EBUSY);
    irq_unregister(line, exclusive_handler);
    KCHECK_EQ(irq_register_shared(line, shared_handler, &x), 0);
    KCHECK_EQ(irq_try_register(line, exclusive_handler), -EBUSY);
    irq_unregister_shared(line, shared_handler, &x);
}

/* Two threads, ideally on two CPUs, ask for the same free line at the
 * same instant: one exclusively, one shared. At most one may win. */
#define RACE_ROUNDS 4000

static struct {
    int      line;
    uint32_t round;                 /* started by the test             */
    uint32_t done[2];               /* the round each racer finished   */
    int      result[2];             /* 0: won                          */
    bool     stop;
} race;
static int race_context;

static int racer(void *argument)
{
    int me = (int)(uintptr_t)argument;
    uint32_t seen = 0;
    for (;;) {
        uint32_t round;
        /* Spin a little (both racers start within a few instructions of
         * each other when they have CPUs of their own), then yield (one
         * CPU: the other racer and the test must get to run). */
        for (uint32_t spins = 0;
             (round = __atomic_load_n(&race.round, __ATOMIC_ACQUIRE)) == seen; spins++) {
            if (__atomic_load_n(&race.stop, __ATOMIC_ACQUIRE))
                return 0;
            if (spins >= 2000)
                thread_yield();
            else
                cpu_relax();
        }
        seen = round;
        int r = me == 0 ? irq_try_register(race.line, exclusive_handler)
                        : irq_register_shared(race.line, shared_handler, &race_context);
        race.result[me] = r;
        __atomic_store_n(&race.done[me], round, __ATOMIC_RELEASE);
    }
}

KTEST(two_drivers_asking_for_one_irq_line_at_once_never_both_get_it)
{
    int line = take_free_line();
    KCHECK(line >= 0);
    if (line < 0)
        return;
    irq_unregister(line, exclusive_handler);
    race.line = line;
    race.round = 0;
    race.done[0] = race.done[1] = 0;
    race.stop = false;
    struct thread *t[2];
    t[0] = thread_create("irq racer x", racer, (void *)0);
    t[1] = thread_create("irq racer s", racer, (void *)1);
    KCHECK(t[0] != NULL && t[1] != NULL);
    uint32_t both = 0, neither = 0, rounds = 0;
    uint64_t deadline = timer_deadline_ms(20000);
    for (uint32_t r = 1; r <= RACE_ROUNDS && t[0] != NULL && t[1] != NULL; r++) {
        __atomic_store_n(&race.round, r, __ATOMIC_RELEASE);
        while ((__atomic_load_n(&race.done[0], __ATOMIC_ACQUIRE) != r ||
                __atomic_load_n(&race.done[1], __ATOMIC_ACQUIRE) != r) &&
               timer_ticks() < deadline)
            thread_yield();
        if (timer_ticks() >= deadline)
            break;
        rounds++;
        bool x = race.result[0] == 0, s = race.result[1] == 0;
        if (x && s)
            both++;
        if (!x && !s)
            neither++;
        if (x)
            irq_unregister(line, exclusive_handler);
        if (s)
            irq_unregister_shared(line, shared_handler, &race_context);
    }
    __atomic_store_n(&race.stop, true, __ATOMIC_RELEASE);
    for (int i = 0; i < 2; i++)
        if (t[i] != NULL)
            thread_join(t[i]);
    kprintf("(%u rounds) ", rounds);
    KCHECK_EQ(rounds, RACE_ROUNDS);
    KCHECK_EQ(both, 0);
    KCHECK_EQ(neither, 0);
}
