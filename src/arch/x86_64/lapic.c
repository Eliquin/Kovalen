/*
 * lapic.c - the local APIC (see lapic.h).
 *
 * Register numbers are the xAPIC memory offsets (Intel SDM vol. 3,
 * chapter "Advanced Programmable Interrupt Controller"). In x2APIC mode
 * the same register is MSR 0x800 + offset / 16.
 */
#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/vectors.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/tsc.h"
#include "drivers/timer.h"
#include "mm/vmm.h"
#include "sched/preempt.h"
#include "lib/panic.h"

#define MSR_APIC_BASE        0x1B
#define APIC_BASE_ENABLE     (1ull << 11)    /* globally enabled          */
#define APIC_BASE_X2APIC     (1ull << 10)    /* x2APIC mode               */
#define APIC_BASE_ADDRESS    0xFFFFFF000ull  /* bits 12-35 (and beyond)   */
#define CPUID_1_EDX_APIC     (1u << 9)

/* Registers. */
#define REG_ID               0x020
#define REG_TPR              0x080           /* task priority             */
#define REG_EOI              0x0B0
#define REG_SVR              0x0F0           /* spurious vector + enable  */
#define REG_ESR              0x280           /* error status              */
#define REG_ICR_LOW          0x300           /* interrupt command         */
#define REG_ICR_HIGH         0x310
#define REG_LVT_TIMER        0x320
#define REG_LVT_LINT0        0x350
#define REG_LVT_LINT1        0x360
#define REG_LVT_ERROR        0x370
#define REG_TIMER_INITIAL    0x380
#define REG_TIMER_CURRENT    0x390
#define REG_TIMER_DIVIDE     0x3E0
#define REG_IRR              0x200           /* 8 registers, 32 vectors each */
#define MSR_TSC_DEADLINE     0x6E0
#define CPUID_1_ECX_TSC_DEADLINE (1u << 24)

#define SVR_ENABLE           (1u << 8)
#define LVT_MASKED           (1u << 16)
#define LVT_TIMER_PERIODIC   (1u << 17)
#define LVT_TIMER_TSC_DEADLINE (2u << 17)
#define LVT_DELIVERY_NMI     (4u << 8)
#define LVT_DELIVERY_EXTINT  (7u << 8)
#define ICR_DELIVERY_NMI     (4u << 8)
#define ICR_LEVEL_ASSERT     (1u << 14)
#define ICR_PENDING          (1u << 12)      /* xAPIC: "still sending"    */
#define TIMER_DIVIDE_BY_16   0x3

static volatile uint32_t *mmio;              /* xAPIC registers, or NULL  */
static bool x2apic;
static uint32_t counts_per_ms;
static bool boot_cpu_enabled;                /* lapic_enable(true) ran    */
static bool boot_lint0_extint;               /* the PIC comes in on LINT0 */

static inline uint32_t lapic_read(uint32_t reg)
{
    if (x2apic)
        return (uint32_t)rdmsr(0x800 + (reg >> 4));
    return mmio[reg / 4];
}

static inline void lapic_write(uint32_t reg, uint32_t value)
{
    if (x2apic)
        wrmsr(0x800 + (reg >> 4), value);
    else
        mmio[reg / 4] = value;
}

bool lapic_x2apic_mode(void)
{
    return x2apic;
}

bool lapic_ready(void)
{
    return x2apic || mmio != NULL;
}

uint32_t lapic_timer_counts_per_ms(void)
{
    return counts_per_ms;
}

bool lapic_probe(const char **reason)
{
    static bool probed;
    if (probed)
        return true;
    uint32_t eax, ebx, ecx, edx;
    cpuid(1, &eax, &ebx, &ecx, &edx);
    if (!(edx & CPUID_1_EDX_APIC)) {
        *reason = "the processor has no local APIC";
        return false;
    }
    uint64_t base = rdmsr(MSR_APIC_BASE);
    if (!(base & APIC_BASE_ENABLE)) {
        /* Switched off by the firmware: the 8259 PIC then talks to the
         * CPU directly, and turning the APIC on would change that wiring.
         * Not worth the risk for a feature the firmware chose to hide. */
        *reason = "the firmware switched the local APIC off";
        return false;
    }
    x2apic = (base & APIC_BASE_X2APIC) != 0;
    if (!x2apic) {
        phys_addr_t physical = base & APIC_BASE_ADDRESS;
        mmio = vmm_map_physical(physical, PAGE_SIZE, VMM_WRITE | VMM_UNCACHED);
        if (mmio == NULL) {
            *reason = "no memory to map the local APIC's registers";
            return false;
        }
    }
    probed = true;
    return true;
}

uint32_t lapic_id(void)
{
    uint32_t id = lapic_read(REG_ID);
    return x2apic ? id : id >> 24;
}

void lapic_enable(bool boot_cpu)
{
    uint32_t svr = lapic_read(REG_SVR);
    bool was_enabled = (svr & SVR_ENABLE) != 0;

    /* Accept every interrupt priority. */
    lapic_write(REG_TPR, 0);
    /* No interrupt for APIC errors (we have no use for them), but clear
     * any recorded ones: the ESR is cleared by writing it. */
    lapic_write(REG_LVT_ERROR, LVT_MASKED | VECTOR_SPURIOUS);
    lapic_write(REG_ESR, 0);
    lapic_write(REG_ESR, 0);
    /* The timer stays masked until lapic_timer_start(). */
    lapic_write(REG_LVT_TIMER, LVT_MASKED | VECTOR_LAPIC_TIMER);

    if (boot_cpu) {
        /*
         * The boot CPU receives the 8259 PIC's interrupts. The firmware
         * wired them up, usually through this APIC's LINT0 pin ("virtual
         * wire mode"). If the APIC was already on, that wiring is live -
         * don't touch it. If it was software-disabled, set up the standard
         * wiring before switching it on: LINT0 = the PIC (ExtINT), LINT1 =
         * NMI.
         */
        if (!was_enabled) {
            lapic_write(REG_LVT_LINT0, LVT_DELIVERY_EXTINT);
            lapic_write(REG_LVT_LINT1, LVT_DELIVERY_NMI);
        }
    } else {
        /* Other CPUs: no PIC (masked LINT0), NMIs still welcome. */
        lapic_write(REG_LVT_LINT0, LVT_MASKED);
        lapic_write(REG_LVT_LINT1, LVT_DELIVERY_NMI);
    }

    /* Software-enable, with vector 255 for "spurious" interrupts. */
    lapic_write(REG_SVR, SVR_ENABLE | VECTOR_SPURIOUS);
    if (boot_cpu) {
        uint32_t lint0 = lapic_read(REG_LVT_LINT0);
        boot_lint0_extint = (lint0 & (LVT_MASKED | (7u << 8))) == LVT_DELIVERY_EXTINT;
        __atomic_store_n(&boot_cpu_enabled, true, __ATOMIC_RELEASE);
    }
}

bool lapic_pic_through_lint0(void)
{
    return lapic_enabled_on_boot_cpu() && boot_lint0_extint;
}

bool lapic_enabled_on_boot_cpu(void)
{
    return __atomic_load_n(&boot_cpu_enabled, __ATOMIC_ACQUIRE);
}

void lapic_eoi(void)
{
    lapic_write(REG_EOI, 0);
}

uint32_t lapic_timer_calibrate(uint64_t (*now_us)(void))
{
    /*
     * Let the timer count down from the top for a known time and see how
     * far it got. The known time comes from a clock we read ourselves
     * (now_us: the PIT or the ACPI PM timer, see timer.c), so this works
     * with interrupts on or off - and on machines whose PIT never
     * interrupts. Called once, on the boot CPU, before the scheduler
     * switches threads.
     */
    const uint64_t window_us = 50000;
    lapic_write(REG_TIMER_DIVIDE, TIMER_DIVIDE_BY_16);
    lapic_write(REG_LVT_TIMER, LVT_MASKED | VECTOR_LAPIC_TIMER);

    uint64_t start = now_us();
    lapic_write(REG_TIMER_INITIAL, 0xFFFFFFFFu);
    uint64_t guard = 0, elapsed = 0;
    while (elapsed < window_us && ++guard < (1ull << 28)) {
        cpu_relax();
        elapsed = now_us() - start;
    }
    uint32_t remaining = lapic_read(REG_TIMER_CURRENT);
    lapic_write(REG_TIMER_INITIAL, 0);

    uint64_t counted = 0xFFFFFFFFu - (uint64_t)remaining;
    if (elapsed < window_us || counted == 0 || remaining == 0)
        return 0;                   /* the clock stood still, or the counter ran out */
    uint64_t per_ms = counted * 1000 / elapsed;
    if (per_ms == 0 || per_ms > 0xFFFFFFFFu)
        return 0;
    counts_per_ms = (uint32_t)per_ms;
    return counts_per_ms;
}

void lapic_timer_set_rate(uint32_t per_ms)
{
    counts_per_ms = per_ms;
}

void lapic_timer_start(void)
{
    KASSERT(counts_per_ms != 0);
    uint32_t period = counts_per_ms * 1000 / TIMER_HZ;
    if (period == 0)
        period = 1;
    lapic_write(REG_TIMER_DIVIDE, TIMER_DIVIDE_BY_16);
    lapic_write(REG_LVT_TIMER, LVT_TIMER_PERIODIC | VECTOR_LAPIC_TIMER);
    lapic_write(REG_TIMER_INITIAL, period);
}

bool lapic_timer_has_tsc_deadline(void)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid(1, &eax, &ebx, &ecx, &edx);
    return (ecx & CPUID_1_ECX_TSC_DEADLINE) != 0;
}

void lapic_timer_set_mode(enum lapic_timer_mode mode)
{
    switch (mode) {
    case LAPIC_TIMER_PERIODIC:
        lapic_timer_start();
        return;
    case LAPIC_TIMER_ONE_SHOT:
        lapic_write(REG_TIMER_INITIAL, 0);
        lapic_write(REG_TIMER_DIVIDE, TIMER_DIVIDE_BY_16);
        lapic_write(REG_LVT_TIMER, VECTOR_LAPIC_TIMER);        /* mode bits 00 */
        return;
    case LAPIC_TIMER_TSC_DEADLINE:
        lapic_write(REG_TIMER_INITIAL, 0);
        lapic_write(REG_LVT_TIMER, LVT_TIMER_TSC_DEADLINE | VECTOR_LAPIC_TIMER);
        /* Intel SDM 10.5.4.1: the LVT write (memory-mapped in xAPIC mode)
         * must be ordered before the first write of IA32_TSC_DEADLINE, or
         * the deadline may be taken in the old mode and dropped. */
        __asm__ volatile ("mfence" ::: "memory");
        wrmsr(MSR_TSC_DEADLINE, 0);
        return;
    }
}

void lapic_timer_arm_counts(uint32_t counts)
{
    lapic_write(REG_TIMER_INITIAL, counts);
}

void lapic_timer_arm_tsc(uint64_t tsc)
{
    wrmsr(MSR_TSC_DEADLINE, tsc);
}

void lapic_timer_stop(void)
{
    /* Cancel first, in whatever mode it is (leaving TSC-deadline mode
     * disarms too, but say it), then mask. */
    if ((lapic_read(REG_LVT_TIMER) & (3u << 17)) == LVT_TIMER_TSC_DEADLINE)
        wrmsr(MSR_TSC_DEADLINE, 0);
    lapic_write(REG_TIMER_INITIAL, 0);
    lapic_write(REG_LVT_TIMER, LVT_MASKED | VECTOR_LAPIC_TIMER);
}

bool lapic_timer_pending(void)
{
    uint32_t reg = REG_IRR + (VECTOR_LAPIC_TIMER / 32) * 0x10;
    return (lapic_read(reg) & (1u << (VECTOR_LAPIC_TIMER % 32))) != 0;
}

/* IPIs not sent because the ICR stayed busy (send), the CPU (index + 1)
 * whose ICR the tests make look busy (0: none), and whether that test
 * also acts as if the TSC's rate were unknown. */
static uint64_t ipi_timeouts;
static uint32_t icr_busy_test_cpu;
static bool icr_busy_test_no_clock;

uint64_t lapic_ipi_timeouts(void)
{
    return __atomic_load_n(&ipi_timeouts, __ATOMIC_RELAXED);
}

void lapic_test_icr_busy(bool busy)
{
    __atomic_store_n(&icr_busy_test_no_clock, false, __ATOMIC_RELAXED);
    __atomic_store_n(&icr_busy_test_cpu, busy ? this_cpu_index() + 1 : 0, __ATOMIC_RELEASE);
}

void lapic_test_icr_busy_no_clock(bool busy)
{
    __atomic_store_n(&icr_busy_test_no_clock, busy, __ATOMIC_RELAXED);
    __atomic_store_n(&icr_busy_test_cpu, busy ? this_cpu_index() + 1 : 0, __ATOMIC_RELEASE);
}

static bool icr_forced_busy(void)
{
    uint32_t test = __atomic_load_n(&icr_busy_test_cpu, __ATOMIC_RELAXED);
    return test != 0 && test == this_cpu_index() + 1;
}

/*
 * xAPIC: wait for the previous IPI to leave the ICR (its "pending" bit).
 * True when it did, false after the bound. Interrupts are off (send).
 *
 * THE BOUND (PLAN.md K1733, the outside review's ARCH-05). This used to be
 * 2^24 polls: uncached register reads with a pause each, near a second on
 * real hardware, all of it with interrupts off. Now it is a time: 10 ms by
 * the TSC. A healthy local APIC sends in well under a microsecond (it only
 * hands the message to the bus), so 10 ms is ten thousand times the need,
 * yet a hundred times below the HPET NMI watchdog's notice (K371: a CPU
 * without a tick for 20 s) and shorter than any lock wait the kernel
 * reports. Linux's careful wait (safe_apic_wait_icr_idle) allows 100 ms,
 * but only at CPU start-up; here a failed send ends in a panic for a TLB
 * shootdown (smp.c, post_and_wait), so the bound must not be so short that
 * a slow moment counts as a dead APIC - and the clock is read BEFORE each
 * poll, so a long stall of this CPU (a system management interrupt, a
 * virtual CPU not scheduled) is always followed by one more look at the
 * ICR, never taken for a busy one. The usual case, an ICR already free,
 * reads no clock at all. Before the TSC's rate is known (hz 0: the early
 * boot; a processor without a usable TSC) it falls back to
 * LAPIC_ICR_WAIT_POLLS polls, a few milliseconds to some tens.
 */
static bool icr_wait_idle(void)
{
    bool forced = icr_forced_busy();
    if (!forced && !(lapic_read(REG_ICR_LOW) & ICR_PENDING))
        return true;
    uint64_t hz = forced && __atomic_load_n(&icr_busy_test_no_clock, __ATOMIC_RELAXED)
                      ? 0 : timer_tsc_hz();
    uint64_t span = hz / 1000000u * LAPIC_ICR_WAIT_US;
    uint64_t start = tsc_read_raw();
    for (uint32_t polls = 1; ; polls++) {
        bool expired = span != 0 ? tsc_read_raw() - start >= span
                                 : polls >= LAPIC_ICR_WAIT_POLLS;
        if (!forced && !(lapic_read(REG_ICR_LOW) & ICR_PENDING))
            return true;
        if (expired)
            return false;
        cpu_relax();
    }
}

/*
 * Writing the low half of the ICR sends the interrupt. In xAPIC mode the
 * target goes into the HIGH half first - two separate writes, so nothing
 * on this CPU may send another IPI in between: interrupts are off for the
 * duration. And the previous IPI must have left (the "pending" bit) before
 * the ICR is reused; if it never does (icr_wait_idle's bound), nothing is
 * written (K876: the old code wrote anyway after its time-out) and the
 * caller hears false.
 */
static bool send(uint32_t apic_id, uint32_t low)
{
    uint64_t flags = irq_save();
    if (x2apic) {
        /* In x2APIC mode the ICR write is a WRMSR, which is NOT serializing
         * (SDM vol. 3, 11.12.3): the IPI may reach the target before this
         * CPU's earlier stores are visible to it - a shootdown's request
         * word, read at once by the target, still clear. mfence makes the
         * stores visible, lfence keeps the WRMSR from starting before
         * (Linux's weak_wrmsr_fence does the same). The MMIO write of
         * xAPIC mode is uncached and ordered after them already. */
        __asm__ volatile ("mfence; lfence" ::: "memory");
        wrmsr(0x800 + (REG_ICR_LOW >> 4), (uint64_t)apic_id << 32 | low);
    } else {
        if (!icr_wait_idle()) {
            __atomic_add_fetch(&ipi_timeouts, 1, __ATOMIC_RELAXED);
            irq_restore(flags);
            return false;
        }
        lapic_write(REG_ICR_HIGH, apic_id << 24);
        lapic_write(REG_ICR_LOW, low);
    }
    irq_restore(flags);
    return true;
}

/* For the NMI test that runs on a program's GS (nmi_test.c): an NMI to
 * `apic_id` written straight into the ICR - no wait for the pending bit
 * (the caller made sure nothing is being sent), no interrupt flag, and
 * above all nothing that reads this CPU's per-CPU data through GS. */
void lapic_test_send_nmi_raw(uint32_t apic_id)
{
    uint32_t low = ICR_LEVEL_ASSERT | ICR_DELIVERY_NMI;
    if (x2apic) {
        __asm__ volatile ("mfence; lfence" ::: "memory");
        wrmsr(0x800 + (REG_ICR_LOW >> 4), (uint64_t)apic_id << 32 | low);
    } else {
        lapic_write(REG_ICR_HIGH, apic_id << 24);
        lapic_write(REG_ICR_LOW, low);
    }
}

bool lapic_send_ipi(uint32_t apic_id, uint8_t vector)
{
    return send(apic_id, ICR_LEVEL_ASSERT | vector);
}

bool lapic_send_nmi(uint32_t apic_id)
{
    return send(apic_id, ICR_LEVEL_ASSERT | ICR_DELIVERY_NMI);
}
