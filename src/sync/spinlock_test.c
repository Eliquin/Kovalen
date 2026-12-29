/*
 * spinlock_test.c - tests for sync/spinlock.h: locking, interrupts, and
 * the deadlock watchdog's option and report (G2c).
 */
#include "sync/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "boot/boot_info.h"
#include "lib/format.h"
#include "lib/string.h"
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
