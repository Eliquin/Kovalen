/*
 * cpu_idle.h - what an idle processor does: its C-states (PLAN.md, K
 * step C). No register is written here: `hlt` and `monitor`/`mwait` only.
 *
 * C-STATES
 * An idle processor sleeps until an interrupt. `hlt` is C1: the core's
 * clock stops, little else. `mwait` with a HINT asks for a deeper state:
 * C1E (lower voltage), C3, C6 (the core's power is cut, its caches
 * flushed), C7-C10 (more of the package off). Deeper saves more but takes
 * longer to wake (the exit latency), so a short sleep should stay shallow.
 *
 * WHERE THE STATES COME FROM, best first
 *   1. the firmware's _CST under the processor objects (src/drivers/acpi/
 *      cstate.c), after telling the firmware (_OSC, else _PDC) that
 *      Kovalen uses MWAIT C-states, as Linux does: each "functional fixed
 *      hardware" entry gives an MWAIT hint and its latency; SystemIO
 *      entries are not used (they need the bus-master handling of old
 *      chipsets);
 *   2. CPUID leaf 5: C1 and, if it lists it, C1E (no latencies there,
 *      so nothing deeper is guessed);
 *   3. `hlt`.
 * Every hint is checked against CPUID leaf 5's sub-state counts. A state
 * deeper than C1E is kept only with ARAT (CPUID.06H:EAX bit 2: the APIC
 * timer keeps running in every C-state) - without it the timer would stop
 * and a sleeping processor might never wake. `idle=halt` (boot option):
 * `hlt` only.
 *
 * WHICH STATE, EACH TIME (cpu_idle_choose: a small "menu" governor)
 * The expected sleep is the time to this processor's next timer event
 * (drivers/timer.c), shortened when the last sleeps were short (twice
 * their average): a processor woken by interrupts every 50 us does not
 * go to C10. The deepest state whose target residency (twice its exit
 * latency, Linux's rule) fits the expected sleep is chosen.
 *
 * MEASURED: each processor counts the sleeps and the time in each state;
 * HWINFO_POWER's `cpu.cstates[]` adds them up (cpu_idle_report).
 */
#ifndef ARCH_X86_64_CPU_IDLE_H
#define ARCH_X86_64_CPU_IDLE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "abi/hwinfo.h"

#define IDLE_STATES_MAX     HWINFO_CSTATES_MAX
#define IDLE_HLT            HWINFO_CSTATE_HLT   /* a state's hint: `hlt`  */
#define IDLE_RECENT         8                   /* sleeps the governor keeps */

struct idle_state {
    char     name[8];
    uint32_t hint;              /* MWAIT's EAX, or IDLE_HLT                 */
    uint32_t latency_us;        /* exit latency                             */
    uint32_t target_us;         /* the shortest sleep it pays off for       */
    uint32_t acpi_type;         /* _CST's type (1-3), 0 if not from _CST    */
};

struct idle_table {
    uint32_t count;
    uint32_t source;            /* HWINFO_IDLE_*                            */
    struct idle_state states[IDLE_STATES_MAX];  /* shallowest first        */
};

/* What CPUID says about MWAIT (cpu_idle_features_now), or a test's. */
struct idle_features {
    bool     mwait;             /* CPUID.01H:ECX bit 3 (MONITOR/MWAIT)      */
    bool     arat;              /* CPUID.06H:EAX bit 2                      */
    uint32_t leaf5_ecx;         /* bit 0: extensions listed                 */
    uint32_t leaf5_edx;         /* sub-states per C-state, 4 bits each      */
};
void cpu_idle_features_now(struct idle_features *out);

/* ---- pure: the KTESTs feed them made-up processors ---------------------- */

/* Is `hint` a state this processor has (leaf 5's count)? Hint 0 (C1) is
 * always usable with MWAIT. */
bool cpu_idle_hint_usable(const struct idle_features *f, uint32_t hint);
/* Does the state stop the APIC timer without ARAT (deeper than C1E)? */
bool cpu_idle_state_deep(const struct idle_state *s);
/* "C1", "C1E", "C3", "C6", "C7", "C8", "C9", "C10" from a hint. */
void cpu_idle_hint_name(uint32_t hint, char *out, size_t size);
/* The table from CPUID alone (leaf 5: C1, C1E), or `hlt`. */
void cpu_idle_from_cpuid(const struct idle_features *f, struct idle_table *out);
/* Keep what this processor can do (hints, ARAT; an MWAIT C1 becomes
 * `hlt` without MWAIT), sorted by latency, without duplicates. */
void cpu_idle_filter(const struct idle_features *f, struct idle_table *t);
/* The expected sleep: until_event_ns, shortened to twice the average of
 * the last `n` sleeps once there are IDLE_RECENT of them. */
uint64_t cpu_idle_predict(uint64_t until_event_ns, const uint64_t *recent_ns, uint32_t n);
/* The deepest state whose target residency fits `predicted_ns`; 0 if
 * none does (state 0 is always allowed). */
uint32_t cpu_idle_choose(const struct idle_table *t, uint64_t predicted_ns);

/* ---- the service ----------------------------------------------------------- */

/* At boot (once the timer runs): CPUID's table, or `hlt` (idle=halt). */
void cpu_idle_init(void);
/* A better table (the firmware's _CST, already filtered): every processor
 * uses it from its next sleep on, its counts starting again. Any number
 * of times a boot (the firmware's _CST again after Notify 0x81, K258):
 * the processors read tables without a lock but say when (cpu_idle.c,
 * `struct installed`), and an install waits for them. False if
 * idle=halt, the table is empty or too long, or a processor did not
 * leave its reading within 10 ms (logged; the table in force stays).
 * Not from interrupt context (it may spin up to that long). */
bool cpu_idle_install(const struct idle_table *t);
/* Installs so far this boot, and those refused (tests, the record). */
void cpu_idle_install_counts(uint32_t *installed, uint32_t *refused);
/* idle=halt? */
bool cpu_idle_halt_only(void);
/* The MWAIT capability bits for _OSC/_PDC: may the firmware offer FFH
 * C-states? (MWAIT present and not idle=halt.) */
bool cpu_idle_mwait_usable(void);
/* _OSC/_PDC told the firmware (cstate.c, for the report). */
void cpu_idle_firmware_told(void);

/* The idle thread (sched.c), interrupts OFF, nothing to run: sleep in the
 * chosen state; returns with interrupts ON. */
void cpu_idle_enter(void);
/* sched.c: this processor switches away from its idle thread at `now_ns`
 * (an interrupt during the sleep made a thread ready). */
void cpu_idle_switched_out(uint64_t now_ns);

/* HWINFO_POWER's idle part: the source, the states, their counts. */
void cpu_idle_report(struct hwinfo_cpu_power *out);
/* The table in force (a copy). */
void cpu_idle_table(struct idle_table *out);
/* Processor `index`: its sleeps and their total length since boot (never
 * reset; an average sleep is the one over the other). */
void cpu_idle_cpu_totals(uint32_t index, uint64_t *sleeps, uint64_t *slept_ns);

#endif
