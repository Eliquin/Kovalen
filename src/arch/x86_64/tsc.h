/*
 * tsc.h - the CPU's time-stamp counter: what it promises, how fast it
 * counts, and keeping the CPUs' counters in step. See tsc.c.
 */
#ifndef ARCH_X86_64_TSC_H
#define ARCH_X86_64_TSC_H

#include <stdint.h>
#include <stdbool.h>

struct cpu;

/* The raw counter of THIS CPU, read in program order: the `lfence` keeps
 * the CPU from reading it early, before the instructions above it (the
 * result would then be a little older than the code expects). */
static inline uint64_t tsc_read_raw(void)
{
    uint32_t low, high;
    __asm__ volatile ("lfence; rdtsc" : "=a"(low), "=d"(high) :: "memory");
    return (uint64_t)high << 32 | low;
}

/* The counter as the boot CPU would read it: this CPU's raw value plus
 * its measured offset (tsc_sync_*). Interrupts must be off (or preemption
 * disabled): a thread moved to another CPU between the two halves would
 * add the wrong CPU's offset. */
uint64_t tsc_read_synced(void);

/* "Invariant TSC" (CPUID 0x80000007, EDX bit 8): the counter runs at one
 * fixed rate whatever the CPU's speed or sleep state, so it is a clock.
 * Without it the rate may follow the CPU's frequency, or stop when a core
 * sleeps. */
bool tsc_is_invariant(void);

/* The counter's rate as the CPU or the hypervisor states it, in Hz, or 0.
 * *exact says whether the number is exact (a crystal frequency times a
 * stated ratio, or a hypervisor's own figure) or only a rounded nominal
 * frequency (CPUID leaf 0x16, in whole MHz). *how names the source. */
uint64_t tsc_cpuid_hz(bool *exact, const char **how);

/*
 * Keeping the counters in step. The boot CPU starts each other CPU and,
 * at the same moment, both run a short hand-shake with interrupts off:
 * the boot CPU calls tsc_sync_master(c) and the new CPU tsc_sync_ap(c).
 * The new CPU learns how far its counter is from the boot CPU's and keeps
 * the difference as its offset. Both give up after a time limit.
 */
enum tsc_sync_state {
    TSC_SYNC_NOT_RUN = 0,
    TSC_SYNC_IN_STEP,       /* within the measurement's error: offset 0 */
    TSC_SYNC_CORRECTED,     /* off by more: the offset corrects it      */
    TSC_SYNC_FAILED,        /* no answer in time: offset 0, not trusted */
};
enum tsc_sync_state tsc_sync_master(struct cpu *c);
void tsc_sync_ap(struct cpu *c);

/* The arithmetic of one hand-shake, separate so it can be tested: given
 * the new CPU's counter before (t0) and after (t1) and the boot CPU's in
 * between (master), the offset to add to the new CPU's counter. */
int64_t tsc_offset_estimate(uint64_t t0, uint64_t master, uint64_t t1);

const char *tsc_sync_state_name(enum tsc_sync_state state);

/*
 * IA32_TSC_ADJUST (MSR 0x3B, CPUID 7.0:EBX bit 1): writing it moves this
 * CPU's counter by the change. tsc_sync_ap() adds the measured offset to
 * it, so the counters themselves agree, and keeps the software offset
 * only for what remains. The decision and the arithmetic, separate so
 * they can be tested:
 *   tsc_adjust_choose       whether to write it, or why not
 *   tsc_adjust_target       the value that moves the counter by `offset`
 *   tsc_adjust_took_effect  measured again: did the write move it?
 */
enum tsc_adjust_choice {
    TSC_ADJUST_NOT_NEEDED = 0,  /* in step already (or not measured)      */
    TSC_ADJUST_NO_MSR,          /* the CPU has no TSC_ADJUST              */
    TSC_ADJUST_VIRTUAL,         /* under a hypervisor: software only      */
    TSC_ADJUST_WRITE,           /* written: the counter was moved         */
    TSC_ADJUST_NO_EFFECT,       /* written, nothing moved: undone         */
};
bool tsc_has_adjust_msr(void);
enum tsc_adjust_choice tsc_adjust_choose(bool needed, bool has_msr, bool hypervisor);
uint64_t tsc_adjust_target(uint64_t current, int64_t offset);
bool tsc_adjust_took_effect(int64_t before, int64_t after);
/* Why the software correction is used ("" when nothing needs saying). */
const char *tsc_adjust_reason(enum tsc_adjust_choice choice);

/* On each CPU's timer interrupt: once a minute, compare its TSC_ADJUST
 * with what was left there at start-up; if firmware changed it (which
 * moves the counter), log it and put it back. Cheap otherwise. */
void tsc_adjust_check(uint64_t now_ms);

#endif
