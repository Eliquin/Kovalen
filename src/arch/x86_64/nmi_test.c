/*
 * nmi_test.c - what an NMI does that no handler claims, and which CPU an
 * NMI during a panic stops (audit 3).
 *
 * An NMI nobody claimed (two that came together are delivered as one; a
 * watcher's and the HPET watchdog's at once) used to stop the machine
 * with "EXCEPTION 2". It is now counted and let go unless the chipset
 * flags a bus or memory error. And during a panic only the CPUs NOT
 * printing the report halt on an NMI: the printing one ignores it (it
 * used to halt itself on the HPET watchdog's NMI, cutting the report
 * off). A real panic ends the test run, so the second part checks the
 * rule that decides it (panic_owner_is) and that no panic is claimed.
 */
#include <stdint.h>
#include "test/ktest.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/cpu.h"
#include "lib/panic.h"
#include "drivers/timer.h"
#include "sched/thread.h"

KTEST(an_nmi_nobody_claims_is_counted_and_let_go)
{
    KCHECK(lapic_ready());
    uint64_t before = idt_unclaimed_nmis();
    /* An NMI to this very CPU, which nothing asked for. */
    uint64_t flags = irq_save();
    lapic_send_nmi(lapic_id());
    irq_restore(flags);
    /* It arrives at once; allow a moment for the IPI. */
    for (int i = 0; i < 100 && idt_unclaimed_nmis() == before; i++)
        thread_sleep_ms(1);
    KCHECK(idt_unclaimed_nmis() >= before + 1);
}

KTEST(an_nmi_during_a_panic_stops_only_the_other_cpus)
{
    KCHECK(!panic_in_progress());
    KCHECK(!panic_here());
    KCHECK(!panic_owner_is(0, 1));                  /* nobody panics */
    KCHECK(panic_owner_is(4, 4));                   /* APIC id 3: this one */
    KCHECK(!panic_owner_is(4, 5));                  /* another CPU's */
    KCHECK(panic_owner_is(PANIC_OWNER_EARLY, 1));   /* before the APIC: one CPU */
    KCHECK(panic_owner_is(PANIC_OWNER_EARLY, 9));
}

/* Port 0x61 names a hardware error only for a status bit whose NMI is
 * enabled: SERR (bit 7) while bit 2 is clear, IOCHK (bit 6) while bit 3
 * is clear. A latched bit with its NMI disabled made every harmless NMI
 * fatal (review of audit 3). Bits 4 and 5 (refresh, PIT 2) mean nothing. */
KTEST(an_nmi_is_a_hardware_error_only_when_its_cause_is_enabled)
{
    KCHECK(!idt_nmi_reason_is_error(0x00));
    KCHECK(!idt_nmi_reason_is_error(0x30));
    KCHECK(idt_nmi_reason_is_error(0x80));
    KCHECK(!idt_nmi_reason_is_error(0x80 | 0x04));
    KCHECK(idt_nmi_reason_is_error(0x40));
    KCHECK(!idt_nmi_reason_is_error(0x40 | 0x08));
    KCHECK(idt_nmi_reason_is_error(0x40 | 0x04));   /* IOCHK on, SERR's off */
}

