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
#include "arch/x86_64/vectors.h"
#include "arch/x86_64/cpu.h"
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

#define SVR_ENABLE           (1u << 8)
#define LVT_MASKED           (1u << 16)
#define LVT_TIMER_PERIODIC   (1u << 17)
#define LVT_DELIVERY_NMI     (4u << 8)
#define LVT_DELIVERY_EXTINT  (7u << 8)
#define ICR_DELIVERY_NMI     (4u << 8)
#define ICR_LEVEL_ASSERT     (1u << 14)
#define ICR_PENDING          (1u << 12)      /* xAPIC: "still sending"    */
#define TIMER_DIVIDE_BY_16   0x3

static volatile uint32_t *mmio;              /* xAPIC registers, or NULL  */
static bool x2apic;
static uint32_t counts_per_ms;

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

uint32_t lapic_timer_counts_per_ms(void)
{
    return counts_per_ms;
}

bool lapic_probe(const char **reason)
{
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
}

void lapic_eoi(void)
{
    lapic_write(REG_EOI, 0);
}

uint32_t lapic_timer_calibrate(void)
{
    /*
     * Let the timer count down from the top for a known time and see how
     * far it got. The known time comes from the PIT's ticks. Preemption is
     * off so we aren't switched out in the middle (which would only make
     * the window longer than measured), but interrupts must stay ON: the
     * PIT's ticks arrive by interrupt.
     */
    const uint64_t window_ticks = timer_ms_to_ticks(50);
    preempt_disable();
    lapic_write(REG_TIMER_DIVIDE, TIMER_DIVIDE_BY_16);
    lapic_write(REG_LVT_TIMER, LVT_MASKED | VECTOR_LAPIC_TIMER);

    /* Start right at a tick boundary, so the window is whole ticks. */
    uint64_t start = timer_ticks();
    uint64_t guard = 0;
    while (timer_ticks() == start && ++guard < (1ull << 30))
        cpu_relax();
    start = timer_ticks();
    lapic_write(REG_TIMER_INITIAL, 0xFFFFFFFFu);
    guard = 0;
    while (timer_ticks() - start < window_ticks && ++guard < (1ull << 32))
        cpu_relax();
    uint32_t remaining = lapic_read(REG_TIMER_CURRENT);
    uint64_t elapsed_ticks = timer_ticks() - start;
    lapic_write(REG_TIMER_INITIAL, 0);
    preempt_enable();

    uint64_t elapsed_ms = timer_ticks_to_ms(elapsed_ticks);
    uint64_t counted = 0xFFFFFFFFu - (uint64_t)remaining;
    if (elapsed_ms == 0 || counted == 0 || remaining == 0)
        return 0;                       /* no PIT, or the counter ran out */
    uint64_t per_ms = counted / elapsed_ms;
    if (per_ms == 0 || per_ms > 0xFFFFFFFFu)
        return 0;
    counts_per_ms = (uint32_t)per_ms;
    return counts_per_ms;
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

/*
 * Writing the low half of the ICR sends the interrupt. In xAPIC mode the
 * target goes into the HIGH half first - two separate writes, so nothing
 * on this CPU may send another IPI in between: interrupts are off for the
 * duration. And the previous IPI must have left (the "pending" bit) before
 * the ICR is reused.
 */
static void send(uint32_t apic_id, uint32_t low)
{
    uint64_t flags = irq_save();
    if (x2apic) {
        wrmsr(0x800 + (REG_ICR_LOW >> 4), (uint64_t)apic_id << 32 | low);
    } else {
        uint32_t guard = 0;
        while ((lapic_read(REG_ICR_LOW) & ICR_PENDING) && ++guard < (1u << 24))
            cpu_relax();
        lapic_write(REG_ICR_HIGH, apic_id << 24);
        lapic_write(REG_ICR_LOW, low);
    }
    irq_restore(flags);
}

void lapic_send_ipi(uint32_t apic_id, uint8_t vector)
{
    send(apic_id, ICR_LEVEL_ASSERT | vector);
}

void lapic_send_nmi(uint32_t apic_id)
{
    send(apic_id, ICR_LEVEL_ASSERT | ICR_DELIVERY_NMI);
}
