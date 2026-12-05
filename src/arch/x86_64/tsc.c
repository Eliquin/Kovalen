/*
 * tsc.c - the CPU's time-stamp counter (TSC).
 *
 * WHAT IT IS
 * Every x86-64 CPU core has a 64-bit counter that goes up by one at a
 * fixed rate - billions of times per second - and `rdtsc` reads it in a
 * few nanoseconds, without asking any chip. No interrupt is involved, so
 * it can't "miss" anything: if the CPU spends 50 ms with interrupts off,
 * or a host machine stops a virtual CPU for a while, the counter has still
 * moved on by exactly that much. That is why the clock (drivers/timer.c)
 * is built on it when it can be.
 *
 * THREE QUESTIONS BEFORE IT CAN BE A CLOCK
 *
 *  1. Does it run at a constant rate? Old CPUs counted CPU cycles, so the
 *     rate changed with the CPU's speed and the counter stopped when the
 *     core slept. CPUs that say "invariant TSC" (CPUID 0x80000007, EDX bit
 *     8: Intel since Nehalem, AMD since Barcelona) count at one rate
 *     always. Without that promise we don't use it as a clock.
 *
 *  2. How fast does it count? Nobody tells us for certain. Some CPUs state
 *     it: CPUID leaf 0x15 gives "TSC = crystal x numerator / denominator",
 *     and on Intel's Skylake to Comet Lake laptop chips (the Legion's) the
 *     crystal field is empty but the crystal is known to be 24 MHz. A
 *     hypervisor (VMware, KVM) may state it in its own leaf 0x40000010.
 *     Otherwise timer.c MEASURES it against a clock whose rate is fixed by
 *     a standard: the HPET, the ACPI PM timer or the PIT.
 *
 *  3. Do all CPUs' counters agree? Each core has its own. They start
 *     together at power-on and run at the same rate, so on a sane machine
 *     they agree to a few counts - but firmware may have written one, or a
 *     hypervisor may start virtual CPUs at different moments. A thread
 *     that reads the time on one CPU and then on another must never see it
 *     go backwards, so we MEASURE each CPU's difference to the boot CPU
 *     when it starts (below) and add it to every reading on that CPU.
 *
 * THE HAND-SHAKE (one per starting CPU, interrupts off on both)
 *
 *     new CPU                          boot CPU
 *     t0 = rdtsc
 *     seq = 2i+1  ------------------>  sees 2i+1
 *                                      value = rdtsc
 *     sees 2i+2   <------------------  seq = 2i+2
 *     t1 = rdtsc
 *
 * The boot CPU's reading happened somewhere between t0 and t1 on the new
 * CPU's counter; if the two messages took equally long, it happened in
 * the middle. So offset = value - (t0 + t1) / 2, give or take half the
 * round trip t1 - t0. We repeat it TSC_SYNC_ROUNDS times and keep the
 * round with the shortest trip: under emulation one virtual CPU may be
 * stopped by the host in the middle of a round, which only makes THAT
 * round long. An offset smaller than the error counts as zero ("in
 * step"); a bigger one is kept and corrects every reading on that CPU.
 * The clock also refuses to go backwards (timer.c), whatever is left.
 */
#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/tsc.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "drivers/timer.h"
#include "lib/panic.h"

#define TSC_SYNC_ROUNDS 32
#define TSC_SYNC_DONE   UINT64_MAX     /* the new CPU's last word in seq */

/* How long each side waits for the other. The new CPU counts loop turns
 * (its clock offset is what it is measuring, so it can't use the clock);
 * a turn is at least a few nanoseconds, so this is at least a second.
 * The boot CPU uses the clock. Under a busy host a virtual CPU can be
 * stopped for tens of milliseconds, so both limits are generous. */
#define TSC_SYNC_AP_SPINS   (1ull << 28)
#define TSC_SYNC_MASTER_MS  1000

uint64_t tsc_read_synced(void)
{
    return tsc_read_raw() + (uint64_t)this_cpu()->tsc_offset;
}

bool tsc_is_invariant(void)
{
    uint32_t max, ebx, ecx, edx;
    cpuid(0x80000000, &max, &ebx, &ecx, &edx);
    if (max < 0x80000007)
        return false;
    uint32_t eax;
    cpuid(0x80000007, &eax, &ebx, &ecx, &edx);
    return (edx & (1u << 8)) != 0;
}

/* VMware and KVM state the TSC rate in kHz in leaf 0x40000010 (other
 * hypervisors use that leaf for other things, so only these two). */
static uint64_t hypervisor_tsc_hz(void)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid(1, &eax, &ebx, &ecx, &edx);
    if (!(ecx & (1u << 31)))
        return 0;                       /* not running under a hypervisor */
    uint32_t max;
    cpuid(0x40000000, &max, &ebx, &ecx, &edx);
    bool vmware = ebx == 0x61774D56 && ecx == 0x4D566572 && edx == 0x65726177; /* "VMwareVMware" */
    bool kvm = ebx == 0x4B4D564B && ecx == 0x564B4D56 && edx == 0x0000004D;    /* "KVMKVMKVM\0\0\0" */
    if (!(vmware || kvm) || max < 0x40000010 || max > 0x400000FF)
        return 0;
    cpuid(0x40000010, &eax, &ebx, &ecx, &edx);
    return (uint64_t)eax * 1000;
}

/* The crystal of Intel CPUs that leave leaf 0x15's crystal field empty.
 * These are the values Intel documents (and Linux uses) for those models. */
static uint64_t known_crystal_hz(void)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid(1, &eax, &ebx, &ecx, &edx);
    uint32_t family = (eax >> 8) & 0xF;
    uint32_t model = (eax >> 4) & 0xF;
    if (family == 6 || family == 15)
        model |= ((eax >> 16) & 0xF) << 4;
    if (family != 6)
        return 0;
    switch (model) {
    case 0x4E: case 0x5E:               /* Skylake laptop and desktop     */
    case 0x8E: case 0x9E:               /* Kaby Lake, Coffee Lake         */
    case 0xA5: case 0xA6:               /* Comet Lake (the Legion 5)      */
        return 24000000;
    case 0x5F:                          /* Denverton                      */
        return 25000000;
    case 0x5C:                          /* Goldmont (Apollo Lake)         */
        return 19200000;
    default:
        return 0;
    }
}

uint64_t tsc_cpuid_hz(bool *exact, const char **how)
{
    *exact = false;
    *how = NULL;

    uint64_t hz = hypervisor_tsc_hz();
    if (hz != 0) {
        *exact = true;
        *how = "stated by the hypervisor";
        return hz;
    }

    uint32_t max, ebx, ecx, edx;
    cpuid(0, &max, &ebx, &ecx, &edx);
    bool intel = ebx == 0x756E6547 && edx == 0x49656E69 && ecx == 0x6C65746E;
    if (!intel || max < 0x15)
        return 0;
    uint32_t denominator, numerator, crystal, unused;
    cpuid(0x15, &denominator, &numerator, &crystal, &unused);
    if (denominator != 0 && numerator != 0) {
        uint64_t crystal_hz = crystal != 0 ? crystal : known_crystal_hz();
        if (crystal_hz != 0) {
            *exact = true;
            *how = crystal != 0 ? "crystal and ratio from CPUID" :
                                  "known 24 MHz crystal and ratio from CPUID";
            return crystal_hz * numerator / denominator;
        }
    }
    /* Leaf 0x16: the base frequency in whole MHz, which is the TSC's rate
     * on these CPUs - but rounded (2496 MHz may read as 2500). */
    if (max >= 0x16) {
        uint32_t base_mhz;
        cpuid(0x16, &base_mhz, &unused, &unused, &unused);
        if (base_mhz != 0) {
            *how = "base frequency from CPUID (rounded)";
            return (uint64_t)base_mhz * 1000000;
        }
    }
    return 0;
}

int64_t tsc_offset_estimate(uint64_t t0, uint64_t master, uint64_t t1)
{
    /* The midpoint without overflow; the difference as a signed number
     * (the counters may be on either side of each other). */
    uint64_t middle = t0 + (t1 - t0) / 2;
    return (int64_t)(master - middle);
}

const char *tsc_sync_state_name(enum tsc_sync_state state)
{
    switch (state) {
    case TSC_SYNC_IN_STEP:   return "in step";
    case TSC_SYNC_CORRECTED: return "corrected";
    case TSC_SYNC_FAILED:    return "not measured";
    default:                 return "not run";
    }
}

/* Publish a result. The first of the two sides to do it wins: the boot
 * CPU giving up (FAILED) and the new CPU finishing can't both count. */
static bool publish(struct cpu *c, enum tsc_sync_state state)
{
    uint32_t expected = TSC_SYNC_NOT_RUN;
    return __atomic_compare_exchange_n(&c->tsc_sync_state, &expected, (uint32_t)state, false,
                                       __ATOMIC_RELEASE, __ATOMIC_ACQUIRE);
}

void tsc_sync_ap(struct cpu *c)
{
    KASSERT(!interrupts_enabled());
    uint64_t best_trip = UINT64_MAX;
    int64_t best_offset = 0;
    bool answered = true;

    for (uint64_t round = 0; round < TSC_SYNC_ROUNDS && answered; round++) {
        uint64_t t0 = tsc_read_raw();
        __atomic_store_n(&c->tsc_sync_seq, 2 * round + 1, __ATOMIC_RELEASE);
        uint64_t spins = 0;
        while (__atomic_load_n(&c->tsc_sync_seq, __ATOMIC_ACQUIRE) != 2 * round + 2) {
            if (++spins > TSC_SYNC_AP_SPINS) {
                answered = false;
                break;
            }
            cpu_relax();
        }
        uint64_t t1 = tsc_read_raw();
        if (!answered)
            break;
        uint64_t master = __atomic_load_n(&c->tsc_sync_value, __ATOMIC_RELAXED);
        if (t1 - t0 < best_trip) {
            best_trip = t1 - t0;
            best_offset = tsc_offset_estimate(t0, master, t1);
        }
    }

    uint64_t error = best_trip / 2 + 1;
    uint64_t distance = best_offset < 0 ? (uint64_t)-best_offset : (uint64_t)best_offset;
    enum tsc_sync_state state;
    if (!answered) {
        state = TSC_SYNC_FAILED;
        best_offset = 0;
    } else if (distance <= error) {
        state = TSC_SYNC_IN_STEP;       /* the difference is within the noise */
        best_offset = 0;
    } else {
        state = TSC_SYNC_CORRECTED;
    }
    c->tsc_offset = best_offset;
    c->tsc_sync_error = answered ? error : 0;
    if (!publish(c, state))
        c->tsc_offset = 0;              /* the boot CPU gave up first */
    __atomic_store_n(&c->tsc_sync_seq, TSC_SYNC_DONE, __ATOMIC_RELEASE);
}

enum tsc_sync_state tsc_sync_master(struct cpu *c)
{
    KASSERT(!interrupts_enabled());
    uint64_t deadline = timer_uptime_ms() + TSC_SYNC_MASTER_MS;
    for (uint64_t round = 0; round < TSC_SYNC_ROUNDS; round++) {
        for (;;) {
            uint64_t seq = __atomic_load_n(&c->tsc_sync_seq, __ATOMIC_ACQUIRE);
            if (seq == 2 * round + 1)
                break;
            if (seq == TSC_SYNC_DONE)   /* it gave up on us */
                goto finished;
            if (timer_uptime_ms() > deadline)
                goto give_up;
            /* Other CPUs may ask us to forget address translations while
             * we wait with interrupts off (smp.c): answer them. */
            smp_service_requests();
            cpu_relax();
        }
        __atomic_store_n(&c->tsc_sync_value, tsc_read_raw(), __ATOMIC_RELAXED);
        __atomic_store_n(&c->tsc_sync_seq, 2 * round + 2, __ATOMIC_RELEASE);
    }
finished:
    while (__atomic_load_n(&c->tsc_sync_seq, __ATOMIC_ACQUIRE) != TSC_SYNC_DONE) {
        if (timer_uptime_ms() > deadline)
            goto give_up;
        smp_service_requests();
        cpu_relax();
    }
    return (enum tsc_sync_state)__atomic_load_n(&c->tsc_sync_state, __ATOMIC_ACQUIRE);

give_up:
    publish(c, TSC_SYNC_FAILED);
    return (enum tsc_sync_state)__atomic_load_n(&c->tsc_sync_state, __ATOMIC_ACQUIRE);
}
