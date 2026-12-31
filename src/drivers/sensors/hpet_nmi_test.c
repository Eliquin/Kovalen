/*
 * hpet_nmi_test.c - the HPET NMI watchdog and the TCO probe (K371, G6).
 *
 *   hpet_nmi_judges_cpus_and_the_watchdog_thread       (pure)
 *   hpet_nmi_resets_only_a_release_kernel_after_60_s   (pure)
 *   hpet_nmi_arrives_every_second_or_says_why_not
 *       armed: the NMIs come (about one a second); not armed: a reason.
 *   hpet_nmi_sees_a_stuck_watchdog_thread
 *       the handler made to see the watchdog thread's rounds frozen, with
 *       a 2 s limit: a LOCKUP event "HPET NMI: the watchdog thread did not
 *       run" appears; a development kernel does not reset.
 *   tco_decodes_its_registers_and_only_reads           (pure + the probe)
 */
#include "test/ktest.h"
#include "drivers/sensors/hpet_nmi.h"
#include "drivers/sensors/tco.h"
#include "drivers/sensors/watchdog.h"
#include "sched/thread.h"
#include "arch/x86_64/idt.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "lib/kprintf.h"

static struct hpet_nmi_signs signs;

static void fresh_signs(uint64_t now_ms)
{
    memset(&signs, 0, sizeof signs);
    signs.now_ms = now_ms;
    signs.cpus = 2;
    signs.online[0] = signs.online[1] = true;
    signs.cpu_still_since[0] = signs.cpu_still_since[1] = now_ms - 500;
    signs.rounds_still_since = now_ms - 900;
    signs.watchdog_running = true;
}

KTEST(hpet_nmi_judges_cpus_and_the_watchdog_thread)
{
    uint32_t cpu;
    uint64_t seconds;
    fresh_signs(100000);
    KCHECK_EQ(hpet_nmi_judge(&signs, &cpu, &seconds), HPET_NMI_FOUND_NOTHING);
    /* CPU 1 without a tick for 25 s. */
    signs.cpu_still_since[1] = 100000 - 25000;
    KCHECK_EQ(hpet_nmi_judge(&signs, &cpu, &seconds), HPET_NMI_FOUND_CPU);
    KCHECK_EQ(cpu, 1);
    KCHECK_EQ(seconds, 25);
    /* ... but offline: not counted. */
    signs.online[1] = false;
    KCHECK_EQ(hpet_nmi_judge(&signs, &cpu, &seconds), HPET_NMI_FOUND_NOTHING);
    /* The thread for 40 s: worse than the CPU's 25. */
    signs.online[1] = true;
    signs.rounds_still_since = 100000 - 40000;
    KCHECK_EQ(hpet_nmi_judge(&signs, &cpu, &seconds), HPET_NMI_FOUND_THREAD);
    KCHECK_EQ(seconds, 40);
    signs.stage_hung = true;
    KCHECK_EQ(hpet_nmi_judge(&signs, &cpu, &seconds), HPET_NMI_FOUND_BOOT);
    /* No watchdog thread at all: its rounds are no sign. */
    signs.watchdog_running = false;
    KCHECK_EQ(hpet_nmi_judge(&signs, &cpu, &seconds), HPET_NMI_FOUND_CPU);
}

KTEST(hpet_nmi_resets_only_a_release_kernel_after_60_s)
{
    KCHECK(!hpet_nmi_should_reset(HPET_NMI_FOUND_THREAD, 600, false));
    KCHECK(!hpet_nmi_should_reset(HPET_NMI_FOUND_THREAD, 59, true));
    KCHECK(hpet_nmi_should_reset(HPET_NMI_FOUND_THREAD, 60, true));
    KCHECK(hpet_nmi_should_reset(HPET_NMI_FOUND_CPU, 61, true));
    KCHECK(!hpet_nmi_should_reset(HPET_NMI_FOUND_NOTHING, 600, true));
}

KTEST(hpet_nmi_arrives_every_second_or_says_why_not)
{
    struct hpet_nmi_status a, b;
    hpet_nmi_status(&a);
    if (!a.armed) {
        kprintf("\n      not armed: %s\n      ", a.why_not);
        KCHECK(a.why_not[0] != '\0');
        return;
    }
    thread_sleep_ms(3500);
    hpet_nmi_status(&b);
    kprintf("\n      comparator %u%s: %lu NMIs in 3.5 s\n      ", b.comparator,
            b.remapped ? " (remapped)" : "", b.nmis - a.nmis);
    KCHECK(b.armed);
    KCHECK(b.nmis >= a.nmis + 2);
    KCHECK(b.nmis <= a.nmis + 6);
}

KTEST(hpet_nmi_sees_a_stuck_watchdog_thread)
{
    struct hpet_nmi_status st;
    hpet_nmi_status(&st);
    if (!st.armed || !watchdog_running())
        return;
    uint32_t before = watchdog_find_events(HWINFO_WD_LOCKUP, "HPET NMI: the watchdog thread",
                                           NULL);
    hpet_nmi_test_limits(0, 2);
    hpet_nmi_test_freeze_rounds(true);
    thread_sleep_ms(4500);
    hpet_nmi_test_freeze_rounds(false);
    hpet_nmi_test_limits(0, 0);
    thread_sleep_ms(1500);                      /* a round logs it */
    watchdog_check_now();
    uint32_t after = watchdog_find_events(HWINFO_WD_LOCKUP, "HPET NMI: the watchdog thread",
                                          NULL);
    KCHECK(after > before);
}

KTEST(tco_decodes_its_registers_and_only_reads)
{
    struct tco_state s;
    /* Decoded at I/O 0x400, base locked; halted, NO_REBOOT set, 10 x 0.6 s. */
    tco_decode(0x0401, 0x0101, 0x0801, 0x0002, 0, 10, &s);
    KCHECK(s.decoded);
    KCHECK(s.base_locked);
    KCHECK_EQ(s.base, 0x400);
    KCHECK(s.halted);
    KCHECK(s.no_reboot);
    KCHECK(!s.locked);
    KCHECK(s.last_reset_tco);
    KCHECK_EQ(s.timeout_ds, 60);
    /* Not decoded: nothing else believed. */
    tco_decode(0x0401, 0x0001, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, &s);
    KCHECK(!s.decoded);
    KCHECK(!s.halted && !s.no_reboot && s.timeout_ds == 0);
    /* The probe on this machine: QEMU has no SMBus at 00:1f.4 (its ICH9's
     * is at 00:1f.3), so it says so and reads nothing more. */
    tco_probe();
    tco_last(&s);
    if (!s.smbus_found)
        KCHECK(!s.decoded && s.base == 0);
}

/* The end of a shutdown that halts the machine stops the NMIs (review r1
 * of audit 13: a release kernel would otherwise reset a computer left at
 * "It is now safe to turn off"): none come while stopped, the status says
 * why; started again (tests only), they come as before. */
static void resume_nmis(void *unused)
{
    (void)unused;
    hpet_nmi_test_resume();
}

KTEST(hpet_nmi_stops_for_the_end_of_a_shutdown)
{
    struct hpet_nmi_status a, b, c;
    hpet_nmi_status(&a);
    if (!a.armed)
        KSKIP("the HPET NMI watchdog is not armed here: %s", a.why_not);
    KCHECK(ktest_at_end(resume_nmis, NULL));
    hpet_nmi_stop();
    hpet_nmi_status(&b);
    uint64_t unclaimed = idt_unclaimed_nmis();
    thread_sleep_ms(2500);
    hpet_nmi_status(&c);
    /* The comparator really off: no NMI arrives unclaimed either. */
    uint64_t unclaimed_while_off = idt_unclaimed_nmis() - unclaimed;
    hpet_nmi_test_resume();
    struct hpet_nmi_status d, e;
    hpet_nmi_status(&d);
    thread_sleep_ms(2500);
    hpet_nmi_status(&e);
    KCHECK(!b.armed);
    KCHECK(strstr(b.why_not, "end of a shutdown") != NULL);
    KCHECK(c.nmis <= b.nmis + 1);               /* one already on its way at most */
    KCHECK(unclaimed_while_off <= 1);
    KCHECK(d.armed);
    KCHECK(e.nmis >= d.nmis + 1);
}
