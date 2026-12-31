/*
 * hpet_nmi.h - the HPET NMI watchdog (PLAN.md K371): an HPET comparator
 * sends the boot CPU an NMI every second, whatever the kernel does, and
 * the handler checks that every CPU still ticks, that the watchdog thread
 * still runs, and that the boot is not hung. hpet_nmi.c explains it all.
 *
 *   hpet_nmi_start()        watchdog_start(), as soon as interrupts are on
 *                           (`nmiwd=off`: not at all)
 *   hpet_nmi_handle(rip)    the NMI handler (idt.c, via watchdog_nmi):
 *                           true if the NMI was the HPET's. No locks.
 *   hpet_nmi_remapping_on() iommu.c, when interrupt remapping goes on
 *   hpet_nmi_stop()         the end of a shutdown that halts the machine
 *                           (shell/power.c): no more NMIs
 */
#ifndef DRIVERS_SENSORS_HPET_NMI_H
#define DRIVERS_SENSORS_HPET_NMI_H

#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/percpu.h"         /* MAX_CPUS */

#define HPET_NMI_PERIOD_MS      1000
#define HPET_NMI_CPU_STALL_S    20      /* a CPU without a tick (the buddy check says 10) */
#define HPET_NMI_THREAD_STALL_S 30      /* the watchdog thread without a round            */
#define HPET_NMI_RESET_S        60      /* a release kernel resets after this long        */

void hpet_nmi_start(void);
bool hpet_nmi_handle(uint64_t rip);
void hpet_nmi_remapping_on(void);
/* No more NMIs (the comparator's interrupt off): for the end of a
 * shutdown that halts every CPU ("It is now safe to turn off the
 * computer") - the handler would see the CPUs stop ticking and a release
 * kernel would reset the machine after HPET_NMI_RESET_S. Any context, no
 * locks; nothing if it is not armed. */
void hpet_nmi_stop(void);

enum hpet_nmi_found {
    HPET_NMI_FOUND_NOTHING = 0,
    HPET_NMI_FOUND_CPU,         /* a CPU has not ticked (interrupts off)      */
    HPET_NMI_FOUND_THREAD,      /* the watchdog thread has not run            */
    HPET_NMI_FOUND_BOOT,        /* ... and the boot stage is hung             */
};

struct hpet_nmi_status {
    bool     armed;             /* NMIs are coming                            */
    bool     remapped;          /* through an interrupt remapping entry       */
    unsigned comparator;        /* which; 0xFF none                           */
    uint64_t nmis;              /* how many came                              */
    uint32_t findings;          /* how many things it found                   */
    char     why_not[96];       /* not armed: why                             */
};
void hpet_nmi_status(struct hpet_nmi_status *out);

/* The watchdog thread: the newest finding not yet taken (false: none). */
struct hpet_nmi_finding {
    enum hpet_nmi_found kind;
    uint32_t cpu;               /* HWINFO_WD_NO_CPU unless kind is CPU        */
    uint64_t seconds;
    uint64_t rip;               /* where the boot CPU was                     */
};
bool hpet_nmi_take_finding(struct hpet_nmi_finding *out);

/* ---- the pure part, for the tests -------------------------------------- */

/* What the handler saw (uptimes in ms). */
struct hpet_nmi_signs {
    uint64_t now_ms;
    uint32_t cpus;
    bool     online[MAX_CPUS];
    uint64_t cpu_still_since[MAX_CPUS];     /* its last beat               */
    uint64_t rounds_still_since;            /* the thread's last round     */
    bool     watchdog_running;
    bool     stage_hung;                    /* boot_stage_hung, now        */
};
/* The worst of it: a CPU still for HPET_NMI_CPU_STALL_S, the thread
 * still for HPET_NMI_THREAD_STALL_S (BOOT if the stage is hung too);
 * *cpu and *seconds say which and how long. */
enum hpet_nmi_found hpet_nmi_judge(const struct hpet_nmi_signs *s, uint32_t *cpu,
                                   uint64_t *seconds);
/* Reset now? Only a release kernel, after HPET_NMI_RESET_S. */
bool hpet_nmi_should_reset(enum hpet_nmi_found found, uint64_t seconds, bool release);

/* Tests: the stall limits in seconds (0: the defaults above); and the
 * handler sees the watchdog thread's rounds frozen (true), as if the
 * thread were stuck; false: as they are. */
void hpet_nmi_test_limits(uint32_t cpu_s, uint32_t thread_s);
void hpet_nmi_test_freeze_rounds(bool frozen);
/* Tests: armed again after hpet_nmi_stop (nothing if it never was, or
 * still is). */
void hpet_nmi_test_resume(void);

#endif
